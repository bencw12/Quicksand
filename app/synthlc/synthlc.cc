// synthlc: a synthetic latency-critical server on Caladan that speaks enough
// of the Redis protocol (RESP) for loadgen's redis apps, with GETs and SETs
// that do not interfere with each other the way they do in single-threaded
// Redis.
//
//   GET key            spin for GET_SPIN_US microseconds, reply nil. Touches
//                      no memory.
//   SET key value ...  allocate exactly the value's size, receive the value
//                      straight into it (so every byte is written), keep it
//                      forever, reply +OK.
//   SETBIT key off 1   allocate off/8+1 bytes and write every byte (no payload
//                      on the wire, so allocation is not network-bound), keep
//                      it forever, reply :0.
//   anything else      reply +OK.
//
// Every connection gets its own thread, and threads run on all of the
// runtime's cores, so a SET stuck allocating does not hold up GETs on other
// connections.
//
// usage: synthlc <caladan.config> <port> <get_spin_us>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <base/time.h>
}

#include "net.h"
#include "runtime.h"
#include "thread.h"

namespace {

int g_port;
uint64_t g_spin_us;
std::atomic<uint64_t> g_allocated{0}, g_sets{0}, g_gets{0};

// Buffered reader over a connection.
struct Reader {
  rt::TcpConn *c;
  char buf[16384];
  size_t pos = 0, end = 0;
  bool fill() {
    ssize_t n = c->Read(buf, sizeof(buf));
    if (n <= 0) return false;
    pos = 0;
    end = n;
    return true;
  }
  // One line without its CRLF.
  bool line(std::string *out) {
    out->clear();
    for (;;) {
      if (pos == end && !fill()) return false;
      char ch = buf[pos++];
      if (ch == '\n') {
        if (!out->empty() && out->back() == '\r') out->pop_back();
        return true;
      }
      out->push_back(ch);
    }
  }
  // Exactly len bytes into dst (dst == nullptr discards them).
  bool bytes(char *dst, size_t len) {
    while (len) {
      if (pos == end) {
        if (dst && len >= sizeof(buf)) {  // large: straight into dst
          ssize_t n = c->Read(dst, len);
          if (n <= 0) return false;
          dst += n;
          len -= n;
          continue;
        }
        if (!fill()) return false;
      }
      size_t n = std::min(len, end - pos);
      if (dst) {
        memcpy(dst, buf + pos, n);
        dst += n;
      }
      pos += n;
      len -= n;
    }
    return true;
  }
};

void spin(uint64_t us) {
  uint64_t t = microtime() + us;
  while (microtime() < t) cpu_relax();
}

void Worker(std::unique_ptr<rt::TcpConn> c) {
  Reader r{c.get()};
  std::string ln, cmd, arg;
  for (;;) {
    if (!r.line(&ln)) return;
    if (ln.empty() || ln[0] != '*') continue;
    int nargs = atoi(ln.c_str() + 1);
    cmd.clear();
    uint64_t setbit_off = 0;
    for (int i = 0; i < nargs; i++) {
      if (!r.line(&ln) || ln.empty() || ln[0] != '$') return;
      size_t len = strtoull(ln.c_str() + 1, nullptr, 10);
      if (i == 2 && cmd == "SET") {
        // The value: allocate exactly, receive into it, never free.
        char *v = static_cast<char *>(malloc(len ? len : 1));
        if (!v || !r.bytes(v, len)) return;
        g_allocated += len;
      } else {
        arg.resize(len);
        if (!r.bytes(arg.data(), len)) return;
        if (i == 0) {
          cmd = arg;
          for (auto &ch : cmd) ch = toupper(ch);
        } else if (i == 2 && cmd == "SETBIT") {
          setbit_off = strtoull(arg.c_str(), nullptr, 10);
        }
      }
      if (!r.bytes(nullptr, 2)) return;  // CRLF
    }
    const char *reply = "+OK\r\n";
    if (cmd == "GET") {
      spin(g_spin_us);
      g_gets++;
      reply = "$-1\r\n";
    } else if (cmd == "SET") {
      g_sets++;
    } else if (cmd == "SETBIT") {
      size_t len = setbit_off / 8 + 1;
      char *v = static_cast<char *>(malloc(len));
      if (!v) return;
      memset(v, 0xa5, len);
      g_allocated += len;
      g_sets++;
      reply = ":0\r\n";
    }
    if (c->WriteFull(reply, strlen(reply)) < 0) return;
  }
}

void Main() {
  std::unique_ptr<rt::TcpQueue> q(
      rt::TcpQueue::Listen({0, static_cast<uint16_t>(g_port)}, 4096));
  if (!q) {
    fprintf(stderr, "listen failed\n");
    exit(1);
  }
  printf("synthlc ready on port %d, GET spin %lu us\n", g_port, g_spin_us);
  fflush(stdout);
  for (;;) {
    rt::TcpConn *c = q->Accept();
    if (!c) break;
    rt::Thread([=] { Worker(std::unique_ptr<rt::TcpConn>(c)); }).Detach();
  }
}

}  // namespace

int main(int argc, char **argv) {
  if (argc != 4) {
    fprintf(stderr, "usage: %s <caladan.config> <port> <get_spin_us>\n", argv[0]);
    return 1;
  }
  g_port = atoi(argv[2]);
  g_spin_us = strtoull(argv[3], nullptr, 10);
  int ret = rt::RuntimeInit(argv[1], [] { Main(); });
  if (ret) fprintf(stderr, "failed to start runtime\n");
  return ret;
}
