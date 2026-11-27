#include <atomic>
#include <cstdlib>
#include <type_traits>

extern "C" {
#include <base/log.h>
#include <runtime/timer.h>
}
#include <runtime.h>

#include "nu/runtime.hpp"
#include "nu/utils/rpc.hpp"

namespace nu {

namespace {

// Command types for the RPC protocol.
enum rpc_cmd : unsigned int {
  call = 0,
  update,
};

// Binary header format for requests sent by client.
struct rpc_req_hdr {
  rpc_cmd cmd;          // the command type
  unsigned int demand;  // number of RPCs waiting to be sent and inflight
  std::size_t len;      // the length of this RPC request
  std::size_t completion_data;  // an opaque token to complete the RPC
};

constexpr rpc_req_hdr MakeCallRequest(unsigned int demand, std::size_t len,
                                      std::size_t completion_data) {
  return rpc_req_hdr{rpc_cmd::call, demand, len, completion_data};
}

constexpr rpc_req_hdr MakeUpdateRequest(unsigned int demand) {
  return rpc_req_hdr{rpc_cmd::update, demand, 0, 0};
}

// Binary header format for responses sent by server.
struct rpc_resp_hdr {
  rpc_cmd cmd;                  // the command type
  unsigned int credits;         // the number of credits available
  ssize_t len;                  // the length of this RPC response,
                                // < 0 indicates an error
  std::size_t completion_data;  // an opaque token to complete the RPC
};

constexpr rpc_resp_hdr MakeCallResponse(unsigned int credits, ssize_t len,
                                        std::size_t completion_data) {
  return rpc_resp_hdr{rpc_cmd::call, credits, len, completion_data};
}

constexpr rpc_resp_hdr MakeUpdateResponse(unsigned int credits) {
  return rpc_resp_hdr{rpc_cmd::update, credits, 0, 0};
}

}  // namespace

namespace rpc_internal {

void RPCCompletion::Poll() const {
  while (rt::access_once(poll_)) {
    get_runtime()->caladan()->unblock_and_relax();
  }
}

void RPCCompletion::Done(ssize_t len, rt::TcpConn *c) {
  if (async_) {
    // The callback may free or reuse this completion.
    auto callback = std::move(callback_);
    callback(len, c);
    return;
  }
  if (unlikely(len < 0)) {
    rc_ = static_cast<RPCReturnCode>(len);
  } else {
    rc_ = kOk;

    if (callback_) {
      callback_(len, c);
    } else if (len) {
      auto buf = std::make_unique_for_overwrite<std::byte[]>(len);
      auto ret = c->ReadFull(buf.get(), len);
      if (unlikely(ret <= 0)) {
        log_err("rpc: ReadFull failed, err = %ld", ret);
      }
      auto span = std::span<const std::byte>(buf.get(), len);
      return_buf_->Reset(span, [buf = std::move(buf)] {});
    }
  }

  poll_ = false;
  w_.Wake();
}

RPCServerWorker::RPCServerWorker(std::unique_ptr<rt::TcpConn> c,
                                 nu::RPCHandler &handler, Counter &counter)
    : c_(std::move(c)),
      handler_(handler),
      close_(false),
      counter_(counter),
      sender_([this] { SendWorker(); }),
      receiver_([this] { ReceiveWorker(); }) {}

RPCServerWorker::~RPCServerWorker() {
  {
    rt::SpinGuard guard(&lock_);
    close_ = true;
    wake_sender_.Wake();
    wake_receiver_.Wake();
    for (auto *w : idle_) w->Wake();
    idle_.clear();
  }

  sender_.Join();
  c_->Shutdown(SHUT_RDWR);
  receiver_.Join();
  // Pool workers that are not inside a handler leave once they see close_.
  for (int i = 0; i < 1000; i++) {
    {
      rt::SpinGuard guard(&lock_);
      for (auto *w : idle_) w->Wake();
      idle_.clear();
      if (!workers_) break;
    }
    timer_sleep(1000);
  }
}

void RPCServerWorker::SendWorker() {
  std::vector<completion> completions;
  std::vector<iovec> iovecs;
  std::vector<rpc_resp_hdr> hdrs;

  while (true) {
    {
      // wait for an actionable state.
      rt::SpinGuard guard(&lock_);
      while (completions_.empty() && !close_) guard.Park(&wake_sender_);

      // gather all queued completions.
      std::move(completions_.begin(), completions_.end(),
                std::back_inserter(completions));
      completions_.clear();
    }
    // Check if the connection is closed.
    if (unlikely(close_ && completions.empty())) break;
    // process each of the requests.
    iovecs.clear();
    hdrs.clear();
    hdrs.reserve(completions.size());
    for (const auto &c : completions) {
      auto span = c.buf.get_buf();
      hdrs.emplace_back(MakeCallResponse(
          credits_, c.rc == kOk ? span.size_bytes() : c.rc, c.completion_data));
      iovecs.emplace_back(&hdrs.back(), sizeof(decltype(hdrs)::value_type));
      if (span.size_bytes() == 0) continue;
      iovecs.emplace_back(const_cast<std::byte *>(span.data()),
                          span.size_bytes());
    }

    // send data on the wire, a bounded number of iovecs per write: the
    // connection copies them onto its stack, and a client that does not wait
    // for replies (RPCClient::CallAsync) can leave many completions queued.
    constexpr std::size_t kMaxIovecsPerWrite = 128;
    for (std::size_t off = 0; off < iovecs.size(); off += kMaxIovecsPerWrite) {
      auto n = std::min(kMaxIovecsPerWrite, iovecs.size() - off);
      ssize_t ret = c_->WritevFull(std::span<const iovec>(&iovecs[off], n));
      if (unlikely(ret <= 0)) {
        log_err("rpc: WritevFull failed, err = %ld", ret);
        return;
      }
    }
    completions.clear();
  }
  if (WARN_ON(c_->Shutdown(SHUT_WR))) c_->Abort();
}

// NU_RPC_MAX_INFLIGHT=n: a connection's receiver stops reading requests while
// n of its handlers have not returned (0, the default: no limit, a thread per
// request however many are outstanding). With a limit, a server that cannot
// keep up leaves requests in the connection, where TCP pushes back on the
// client, instead of accumulating a thread for each.
static const unsigned int kMaxInflightEnv = [] {
  auto *e = getenv("NU_RPC_MAX_INFLIGHT");
  return e ? static_cast<unsigned int>(std::max(0, atoi(e))) : 0u;
}();

const unsigned int RPCServerWorker::max_inflight_ = kMaxInflightEnv;

inline void RPCServerWorker::AdmitOne() {
  if (!kMaxInflightEnv) return;
  rt::SpinGuard guard(&lock_);
  while (inflight_ >= kMaxInflightEnv) guard.Park(&wake_receiver_);
  inflight_++;
}

// NU_RPC_POOL=n: a connection's requests are run by at most n long-lived
// worker threads that take them from a queue, instead of by a new thread
// each (0, the default). Workers are started on demand. The queue holds at
// most kPoolQueuePerWorker requests per worker; beyond that the receiver
// stops reading, so a server that cannot keep up leaves requests in the
// connection. A handler may block; it then occupies its worker. A worker whose
// handler migrates away with its proclet never returns here and is replaced
// (WorkerLost, called when its reply is forwarded back).
static const unsigned int kPoolEnv = [] {
  auto *e = getenv("NU_RPC_POOL");
  return e ? static_cast<unsigned int>(std::max(0, atoi(e))) : 0u;
}();
constexpr unsigned int kPoolQueuePerWorker = 4;

void RPCServerWorker::Dispatch(Job &&job) {
  bool spawn = false;
  {
    rt::SpinGuard guard(&lock_);
    while (jobs_.size() >= kPoolEnv * kPoolQueuePerWorker && !close_)
      guard.Park(&wake_receiver_);
    jobs_.emplace_back(std::move(job));
    if (!idle_.empty()) {
      auto *w = idle_.back();
      idle_.pop_back();
      w->Wake();
    } else if (workers_ < kPoolEnv) {
      workers_++;
      spawn = true;
    }
  }
  if (spawn) rt::Spawn([this] { WorkerLoop(); });
}

void RPCServerWorker::WorkerLoop() {
  rt::ThreadWaker waker;
  while (true) {
    Job job;
    {
      rt::SpinGuard guard(&lock_);
      while (jobs_.empty()) {
        if (unlikely(close_)) {
          workers_--;
          return;
        }
        idle_.push_back(&waker);
        guard.Park(&waker);
      }
      job = std::move(jobs_.front());
      jobs_.pop_front();
      if (jobs_.size() + 1 == kPoolEnv * kPoolQueuePerWorker)
        wake_receiver_.Wake();
    }
    auto returner = RPCReturner(this, job.completion_data);
    handler_(std::span<std::byte>{job.buf.get(), job.len}, &returner);
    counter_.dec();
  }
}

void RPCServerWorker::WorkerLost() {
  if (!kPoolEnv) return;
  bool spawn = false;
  {
    rt::SpinGuard guard(&lock_);
    workers_--;
    if (!jobs_.empty() && idle_.empty() && workers_ < kPoolEnv) {
      workers_++;
      spawn = true;
    }
  }
  if (spawn) rt::Spawn([this] { WorkerLoop(); });
}

void RPCServerWorker::ReceiveWorker() {
  while (true) {
    // Read the request header.
    rpc_req_hdr hdr;
    ssize_t ret = c_->ReadFull(&hdr, sizeof(hdr));
    if (unlikely(ret == 0)) break;
    if (unlikely(ret < 0)) {
      log_err("rpc: ReadFull failed, err = %ld", ret);
      break;
    }

    // Parse the request header.
    std::size_t completion_data = hdr.completion_data;
    demand_ = hdr.demand;
    if (hdr.cmd != rpc_cmd::call) continue;

    // Spawn a handler with no argument data provided.
    if (hdr.len == 0) {
      counter_.inc();
      AdmitOne();
      if (kPoolEnv) {
        Dispatch(Job{nullptr, 0, completion_data});
        continue;
      }
      // TODO: avoid dynamic memory allocation.
      rt::Spawn([this, completion_data]() {
        auto returner = RPCReturner(this, completion_data);
        handler_(std::span<std::byte>{}, &returner);
        counter_.dec();
      });
      continue;
    }

    // Allocate and fill a buffer with the argument data.
    auto buf = std::make_unique_for_overwrite<std::byte[]>(hdr.len);
    ret = c_->ReadFull(buf.get(), hdr.len);
    if (unlikely(ret == 0)) break;
    if (unlikely(ret < 0)) {
      log_err("rpc: ReadFull failed, err = %ld", ret);
      return;
    }

    // Spawn a handler with argument data provided.
    counter_.inc();
    AdmitOne();
    if (kPoolEnv) {
      Dispatch(Job{std::move(buf), hdr.len, completion_data});
      continue;
    }
    // TODO: avoid dynamic memory allocation.
    rt::Spawn(
        [this, completion_data, b = std::move(buf), len = hdr.len]() mutable {
          auto returner = RPCReturner(this, completion_data);
          handler_(std::span<std::byte>{b.get(), len}, &returner);
          counter_.dec();
        });
  }

  // Wake the sender to close the connection.
  {
    rt::SpinGuard guard(&lock_);
    close_ = true;
    wake_sender_.Wake();
  }
}

RPCFlow::~RPCFlow() {
  {
    rt::SpinGuard guard(&lock_);
    close_ = true;
    wake_sender_.Wake();
  }
  sender_.Join();
  receiver_.Join();
}

namespace {

// Set NU_RPC_NO_BATCH=1 to send without the adaptive batching wait.
const bool kNoBatchEnv = [] {
  auto *env = getenv("NU_RPC_NO_BATCH");
  return env && env[0] == '1';
}();

std::atomic<uint64_t> sends_total, reqs_total, yields_total, no_wait_total,
    batch_full_total, timeout_reqs_total, timeout_empty_total;

void flush_send_stats(RPCFlow::SendStats *s) {
  sends_total.fetch_add(s->sends, std::memory_order_relaxed);
  reqs_total.fetch_add(s->reqs, std::memory_order_relaxed);
  yields_total.fetch_add(s->yields, std::memory_order_relaxed);
  no_wait_total.fetch_add(s->no_wait, std::memory_order_relaxed);
  batch_full_total.fetch_add(s->batch_full, std::memory_order_relaxed);
  timeout_reqs_total.fetch_add(s->timeout_reqs, std::memory_order_relaxed);
  timeout_empty_total.fetch_add(s->timeout_empty, std::memory_order_relaxed);
  *s = {};
}

}  // namespace

RPCFlow::SendStats RPCFlow::send_stats() {
  return {sends_total.load(),        reqs_total.load(),
          yields_total.load(),       no_wait_total.load(),
          batch_full_total.load(),   timeout_reqs_total.load(),
          timeout_empty_total.load()};
}

inline bool RPCFlow::EnoughBatching() {
  return reqs_.size() >= kReqBatchSize ||
         microtime() - last_sent_us_ >= kBatchTimeoutUs;
}

void RPCFlow::SendWorker() {
  std::vector<req_ctx> reqs;
  std::vector<iovec> iovecs;
  std::vector<rpc_req_hdr> hdrs;
  SendStats stats{};

  while (true) {
    unsigned int demand, inflight;
    bool close;

    // adapative batching.
    uint64_t yields = 0;
    while (kEnableAdaptiveBatching && !kNoBatchEnv && !EnoughBatching()) {
      rt::Yield();
      yields++;
    }
    stats.yields += yields;
    stats.no_wait += !yields;
    auto queued = reqs_.size();
    if (queued >= kReqBatchSize) {
      stats.batch_full++;
    } else if (queued) {
      stats.timeout_reqs++;
    } else {
      stats.timeout_empty++;
    }

    {
      // wait for an actionable state.
      rt::SpinGuard guard(&lock_);
      inflight = sent_count_ - recv_count_;
      while ((reqs_.empty() || inflight >= credits_) &&
             !(close_ && reqs_.empty())) {
        guard.Park(&wake_sender_);
        inflight = sent_count_ - recv_count_;
      }

      // gather queued requests up to the credit limit.
      last_sent_us_ = microtime();
      // Bounded: the connection copies the iovecs of one write onto its
      // stack, and with asynchronous callers (RPCClient::CallAsync) the
      // queue is not limited by the number of calling threads.
      constexpr std::size_t kMaxSendBatch = 64;
      while (!reqs_.empty() && inflight < credits_ &&
             reqs.size() < kMaxSendBatch) {
        reqs.emplace_back(reqs_.front());
        reqs_.pop();
        inflight++;
      }
      sent_count_ += reqs.size();
      close = close_ && reqs_.empty();
      demand = inflight;
    }
    stats.sends++;
    stats.reqs += reqs.size();
    if (stats.sends >= 64) {
      flush_send_stats(&stats);
    }

    // Check if it is time to close the connection.
    if (unlikely(close)) break;

    // construct a scatter-gather list for all the pending requests.
    iovecs.clear();
    hdrs.clear();
    hdrs.reserve(reqs.size());
    for (const auto &r : reqs) {
      auto &span = r.payload;
      hdrs.emplace_back(
          MakeCallRequest(demand, span.size_bytes(),
                          reinterpret_cast<std::size_t>(r.completion)));
      iovecs.emplace_back(&hdrs.back(), sizeof(decltype(hdrs)::value_type));
      if (span.size_bytes() == 0) continue;
      iovecs.emplace_back(const_cast<std::byte *>(span.data()),
                          span.size_bytes());
    }

    // send data on the wire.
    ssize_t ret = c_->WritevFull(std::span<const iovec>(iovecs));
    if (unlikely(ret <= 0)) {
      log_err("rpc: WritevFull failed, err = %ld", ret);
      return;
    }
    reqs.clear();
  }

  // send FIN on the wire.
  if (WARN_ON(c_->Shutdown(SHUT_WR))) c_->Abort();
}

void RPCFlow::ReceiveWorker() {
  while (true) {
    // Read the response header.
    rpc_resp_hdr hdr;
    ssize_t ret = c_->ReadFull(&hdr, sizeof(hdr));
    if (unlikely(ret <= 0)) {
      log_err("rpc: ReadFull failed, err = %ld", ret);
      return;
    }

    // Check if we should wake the sender.
    {
      rt::SpinGuard guard(&lock_);
      unsigned int inflight = sent_count_ - ++recv_count_;
      // credits_ = hdr.credits;
      if (credits_ > inflight && !reqs_.empty()) wake_sender_.Wake();
    }

    if (hdr.cmd != rpc_cmd::call) continue;

    // Check if there is no return data.
    auto *completion = reinterpret_cast<RPCCompletion *>(hdr.completion_data);
    completion->Done(hdr.len, c_.get());
  }
}

std::unique_ptr<RPCFlow> RPCFlow::New(unsigned int cpu_affinity,
                                      netaddr raddr) {
  std::unique_ptr<rt::TcpConn> c;
  for (int tries = 0;; tries++) {
    int err;
    c.reset(rt::TcpConn::DialAffinity(cpu_affinity, raddr, &err));
    if (c) break;
    fprintf(stderr, "RPCFlow::New: dial with affinity %u to %x:%u failed: %d\n",
            cpu_affinity, raddr.ip, raddr.port, err);
    BUG_ON(tries >= 4);
    timer_sleep(100 * 1000);
  }
  std::unique_ptr<RPCFlow> f = std::make_unique<RPCFlow>(std::move(c));
  f->sender_ = rt::Thread([f = f.get()] { f->SendWorker(); });
  f->receiver_ = rt::Thread([f = f.get()] { f->ReceiveWorker(); });
  return f;
}

}  // namespace rpc_internal

std::unique_ptr<RPCClient> RPCClient::Dial(netaddr raddr) {
  unsigned int per_core = 1;
  if (auto *e = getenv("NU_RPC_FLOWS_PER_CORE")) {
    per_core = std::max(1, atoi(e));
  }
  std::vector<std::unique_ptr<RPCFlow>> v;
  for (unsigned int i = 0; i < rt::RuntimeMaxCores(); ++i) {
    for (unsigned int j = 0; j < per_core; ++j) {
      v.emplace_back(RPCFlow::New(i, raddr));
    }
  }
  return std::unique_ptr<RPCClient>(
      new RPCClient(std::move(v), raddr, per_core));
}

RPCServerListener::RPCServerListener(uint16_t port, RPCHandler &&handler)
    : handler_(std::move(handler)) {
  q_.reset(rt::TcpQueue::Listen({0, port}, 4096));
  BUG_ON(!q_);

  listener_ = rt::Thread([&]() mutable {
    rt::TcpConn *c;
    while ((c = q_->Accept())) {
      workers_.emplace_back(new rpc_internal::RPCServerWorker(
          std::unique_ptr<rt::TcpConn>(c), handler_, counter_));
    }
  });
}

RPCServerListener::~RPCServerListener() {
  q_->Shutdown();
  listener_.Join();

  while (counter_.get()) {
    rt::Yield();
  }
}

}  // namespace nu
