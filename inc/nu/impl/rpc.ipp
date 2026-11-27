namespace nu {

namespace rpc_internal {

class RPCServerWorker {
 public:
  RPCServerWorker(std::unique_ptr<rt::TcpConn> c, nu::RPCHandler &handler,
                  Counter &counter);
  ~RPCServerWorker();

  // Sends the return results of an RPC.
  void Return(RPCReturnCode rc, RPCReturnBuffer &&buf,
              std::size_t completion_data);

 private:
  // Internal worker threads for sending and receiving.
  void SendWorker();
  void ReceiveWorker();

  struct completion {
    RPCReturnCode rc;
    RPCReturnBuffer buf;
    std::size_t completion_data;
  };

  rt::Spin lock_;
  std::unique_ptr<rt::TcpConn> c_;
  nu::RPCHandler &handler_;
  bool close_;
  Counter &counter_;
  rt::ThreadWaker wake_sender_;
  // Admission (NU_RPC_MAX_INFLIGHT): requests of this connection that have
  // not been answered, and the receiver waiting for one of them to be.
  rt::ThreadWaker wake_receiver_;
  unsigned int inflight_ = 0;
  static const unsigned int max_inflight_;
  void AdmitOne();
  // Worker pool (NU_RPC_POOL), see rpc.cpp.
  struct Job {
    std::unique_ptr<std::byte[]> buf;
    std::size_t len;
    std::size_t completion_data;
  };
  std::deque<Job> jobs_;
  std::vector<rt::ThreadWaker *> idle_;
  unsigned int workers_ = 0;
  void Dispatch(Job &&job);
  void WorkerLoop();

 public:
  // The pool worker that was running a request has left this node with a
  // migrating proclet and will not come back for another.
  void WorkerLost();

 private:
  std::vector<completion> completions_;
  float credits_;
  unsigned int demand_;
  rt::Thread sender_;
  rt::Thread receiver_;
};

inline void RPCServerWorker::Return(RPCReturnCode rc, RPCReturnBuffer &&buf,
                                    std::size_t completion_data) {
  rt::SpinGuard guard(&lock_);
  completions_.emplace_back(rc, std::move(buf), completion_data);
  wake_sender_.Wake();
  // Counted here, not when the handler's thread ends: a handler that migrates
  // with its proclet never returns on this node, but its reply does come
  // back through here.
  if (inflight_ && inflight_-- == max_inflight_) wake_receiver_.Wake();
}

inline void RPCFlow::Call(std::span<const std::byte> src, RPCCompletion *c) {
  rt::SpinGuard guard(&lock_);
  reqs_.emplace(req_ctx{src, c});
  if (sent_count_ - recv_count_ < credits_) wake_sender_.Wake();
}

}  // namespace rpc_internal

inline RPCReturner::RPCReturner(void *rpc_server, std::size_t completion_data)
    : rpc_server_(rpc_server), completion_data_(completion_data) {}

inline void RPCReturner::Return(RPCReturnCode rc,
                                std::span<const std::byte> buf,
                                std::move_only_function<void()> deleter_fn) {
  auto rpc_server =
      reinterpret_cast<rpc_internal::RPCServerWorker *>(rpc_server_);
  rpc_server->Return(rc, RPCReturnBuffer(buf, std::move(deleter_fn)),
                     completion_data_);
}

inline void RPCReturner::WorkerMigrated() {
  reinterpret_cast<rpc_internal::RPCServerWorker *>(rpc_server_)->WorkerLost();
}

inline void RPCReturner::Return(RPCReturnCode rc) {
  auto rpc_server =
      reinterpret_cast<rpc_internal::RPCServerWorker *>(rpc_server_);
  rpc_server->Return(rc, RPCReturnBuffer(), completion_data_);
}

inline RPCReturnCode RPCClient::Call(std::span<const std::byte> args,
                                     RPCCallback &&callback) {
  RPCCompletion completion(std::move(callback));
  {
    rt::Preempt p;
    if (!p.IsHeld()) {
      rt::PreemptGuardAndPark guard(&p);
      pick_flow(p.get_cpu())->Call(args, &completion);
    } else {
      pick_flow(p.get_cpu())->Call(args, &completion);
    }
  }
  return completion.get_return_code();
}

inline void RPCClient::CallAsync(std::span<const std::byte> args,
                                 rpc_internal::RPCCompletion *completion) {
  rt::Preempt p;
  bool held = p.IsHeld();
  if (!held) p.Lock();
  pick_flow(p.get_cpu())->Call(args, completion);
  if (!held) p.Unlock();
}

inline RPCReturnCode RPCClient::Call(std::span<const std::byte> args,
                                     RPCReturnBuffer *return_buf) {
  RPCCompletion completion(return_buf);
  {
    rt::Preempt p;
    if (!p.IsHeld()) {
      rt::PreemptGuardAndPark guard(&p);
      pick_flow(p.get_cpu())->Call(args, &completion);
    } else {
      pick_flow(p.get_cpu())->Call(args, &completion);
    }
  }
  return completion.get_return_code();
}

}  // namespace nu
