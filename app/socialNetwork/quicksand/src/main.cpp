#include <iostream>
#include <memory>
#include <nu/proclet.hpp>
#include <nu/runtime.hpp>
#include <nu/sharded_service.hpp>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
#include <runtime/net.h>
}

#include "BackEndService.hpp"
#include "client.hpp"
#include "initializer.hpp"

using namespace social_network;

static std::vector<double> parse_list(const std::string &s) {
  std::vector<double> v;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    v.push_back(std::stod(item));
  }
  return v;
}

// app args: client_ip mops [step_at_s step_mops [duration_s [out_prefix
// [go_file [mix [init_posts [tl [zipf]]]]]]]], where step_at_s and step_mops
// are comma-separated lists of the same length (0 0: constant load), mix is
// the percent of user timeline, home timeline, compose post and remove posts
// requests (e.g. 65,35,0,0; follow gets the remainder), init_posts=1 gives
// every user 1-20 posts before the run, tl=count,lo,hi reads count posts per
// timeline read starting uniformly in [lo, hi] (default 1,1,100), and zipf
// is the Zipf exponent for picking users (default 0: uniform)
void DoWork(int argc, char **argv) {
  uint32_t client_ip = MAKE_IP_ADDR(18, 18, 1, 100);
  BenchConfig cfg;
  if (argc > 1) client_ip = nu::str_to_ip(argv[1]);
  if (argc > 2) cfg.mops = std::stod(argv[2]);
  if (argc > 4) {
    cfg.step_at_s = parse_list(argv[3]);
    cfg.step_mops = parse_list(argv[4]);
    BUG_ON(cfg.step_at_s.size() != cfg.step_mops.size());
    if (cfg.step_at_s.size() == 1 && cfg.step_at_s[0] == 0) {
      cfg.step_at_s.clear();
      cfg.step_mops.clear();
    }
  }
  if (argc > 5) cfg.duration_s = std::stod(argv[5]);
  if (argc > 6) cfg.out_prefix = argv[6];
  if (argc > 7) cfg.go_file = argv[7];
  if (argc > 8) {
    auto mix = parse_list(argv[8]);
    BUG_ON(mix.size() != 4);
    cfg.mix.assign(mix.begin(), mix.end());
  }
  bool init_posts = argc > 9 && std::string(argv[9]) == "1";
  if (argc > 10) {
    // count:lo:hi
    auto tl = parse_list(argv[10]);
    BUG_ON(tl.size() != 3);
    cfg.tl_count = tl[0];
    cfg.tl_start_lo = tl[1];
    cfg.tl_start_hi = tl[2];
  }
  if (argc > 11) cfg.zipf = std::stod(argv[11]);

  auto *hybrid_env = getenv("SN_HYBRID");
  bool hybrid = hybrid_env && std::string(hybrid_env) == "1";
  // SN_HYBRID=nu: the Nu artifact's architecture. Timelines hold post ids as in
  // split, and one pinned entry on this server runs all the request logic, so
  // only data shards can migrate.
  bool nu_arch = hybrid_env && std::string(hybrid_env) == "nu";
  auto states = make_states(hybrid);
  std::cout << "states: "
            << (nu_arch  ? "nu (pinned entry, timelines hold post ids)"
                : hybrid ? "hybrid (posts stored in timelines)"
                         : "split (timelines hold post ids)")
            << std::endl;
  auto backend = nu::make_proclet<BackEndService>(
      std::forward_as_tuple(states), nu_arch, std::nullopt,
      nu_arch ? std::optional<uint32_t>(get_cfg_ip()) : std::nullopt);
  uint32_t num_nodes;
  {
    auto initializer =
        nu::make_proclet<Initializer>(std::forward_as_tuple(backend, init_posts));
    num_nodes = initializer.run(&Initializer::init);
  }
  std::cout << "graph loaded" << std::endl;
  auto client = nu::make_proclet<Client>(
      std::forward_as_tuple(num_nodes, states, cfg, backend, nu_arch), true,
      std::nullopt,
      client_ip);
  client.run(&Client::bench);
  std::cout << "bench done" << std::endl;
}

int main(int argc, char **argv) {
  return nu::runtime_main_init(argc, argv,
                               [](int argc, char **argv) { DoWork(argc, argv); });
}
