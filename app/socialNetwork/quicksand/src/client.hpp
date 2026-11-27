#pragma once

#include <memory>
#include <nu/proclet.hpp>
#include <nu/utils/perf.hpp>
#include <random>

#include "BackEndService.hpp"

namespace social_network {

struct UserTimelineRequest : nu::PerfRequest {
  int64_t user_id;
  int32_t start;
  int32_t stop;
};

struct HomeTimelineRequest : nu::PerfRequest {
  int64_t user_id;
  int32_t start;
  int32_t stop;
};

struct ComposePostRequest : nu::PerfRequest {
  std::string username;
  int64_t user_id;
  std::string text;
  std::vector<int64_t> media_ids;
  std::vector<std::string> media_types;
  social_network::PostType::type post_type;
};

struct RemovePostsRequest : nu::PerfRequest {
  int64_t user_id;
  int32_t start;
  int32_t stop;
};

struct FollowReq : nu::PerfRequest {
  int64_t user_id;
  int64_t followee_id;
};

// Load schedule, passed from the main server's command line.
struct BenchConfig {
  double mops = 1.5;
  std::vector<double> step_at_s;  // empty: constant load
  std::vector<double> step_mops;
  double duration_s = 60;
  std::string out_prefix;  // output files go to <out_prefix>timeseries...
  std::string go_file;     // if set, wait for this file before benching
  // Percent of user timeline, home timeline, compose post and remove posts
  // requests; follow requests get the remainder.
  std::vector<uint32_t> mix = {55, 30, 14, 1};
  // Timeline reads return posts [start, start + tl_count) of the timeline,
  // start uniform in [tl_start_lo, tl_start_hi].
  uint32_t tl_count = 1;
  uint32_t tl_start_lo = 1;
  uint32_t tl_start_hi = 100;
  // Users are picked Zipf(zipf)-distributed over a fixed shuffle of the ids;
  // 0 picks them uniformly.
  double zipf = 0;

  template <class Archive>
  void serialize(Archive &ar) {
    ar(mops, step_at_s, step_mops, duration_s, out_prefix, go_file, mix,
       tl_count, tl_start_lo, tl_start_hi, zipf);
  }
};

class Client : public nu::PerfAdapter {
 public:
  Client(uint32_t num_nodes, States states, BenchConfig cfg,
         nu::Proclet<BackEndService> entry, bool use_entry);
  void bench();

 private:
  struct SocialNetPerfThreadState : nu::PerfThreadState {
    SocialNetPerfThreadState(
        uint32_t num_nodes,
        const nu::ShardedStatelessService<BackEndService> &s,
        States *states, nu::Proclet<BackEndService> *entry,
        const BenchConfig &cfg, const std::vector<double> *zipf_cdf,
        const std::vector<uint32_t> *zipf_users);
    int64_t pick_user();

    nu::ShardedStatelessService<BackEndService> service;
    States *states;  // hybrid: timeline reads go straight to the data shard
    nu::Proclet<BackEndService> *entry;  // nu: all requests go to the entry
    std::mt19937 gen;
    std::uniform_int_distribution<> dist_1_100;
    std::uniform_int_distribution<> dist_1_numusers;
    std::uniform_int_distribution<> dist_0_charsetsize;
    std::uniform_int_distribution<> dist_0_maxnummentions;
    std::uniform_int_distribution<> dist_0_maxnumurls;
    std::uniform_int_distribution<> dist_0_maxnummedias;
    std::uniform_int_distribution<int64_t> dist_0_maxint64;
    std::uniform_int_distribution<> dist_tl_start;
    std::uniform_real_distribution<> dist_0_1;
    const std::vector<double> *zipf_cdf;     // null: uniform users
    const std::vector<uint32_t> *zipf_users;  // rank -> user id
  };

  constexpr static uint32_t kNumThreads = 200;
  constexpr static char kCharSet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
      "abcdefghijklmnopqrstuvwxyz";
  constexpr static uint32_t kTextLen = 500;
  constexpr static uint32_t kUrlLen = 64;
  constexpr static uint32_t kMaxNumMentionsPerText = 2;
  constexpr static uint32_t kMaxNumUrlsPerText = 2;
  constexpr static uint32_t kMaxNumMediasPerText = 2;
  constexpr static uint64_t kTimeSeriesIntervalUs = 10 * 1000;
  friend class nu::PerfAdapter;
  uint32_t num_nodes_;
  BenchConfig cfg_;
  std::vector<double> zipf_cdf_;
  std::vector<uint32_t> zipf_users_;
  States states_;
  nu::ShardedStatelessService<BackEndService> service_;
  nu::Proclet<BackEndService> entry_;
  bool use_entry_;

  std::unique_ptr<nu::PerfThreadState> create_thread_state();
  std::unique_ptr<nu::PerfRequest> gen_req(nu::PerfThreadState *perf_state);
  bool serve_req(nu::PerfThreadState *perf_state,
                 const nu::PerfRequest *perf_req);
  std::unique_ptr<UserTimelineRequest> gen_user_timeline_req(
      SocialNetPerfThreadState *state);
  std::unique_ptr<HomeTimelineRequest> gen_home_timeline_req(
      SocialNetPerfThreadState *state);
  std::unique_ptr<ComposePostRequest> gen_compose_post_req(
      SocialNetPerfThreadState *state);
  std::unique_ptr<RemovePostsRequest> gen_remove_posts_req(
      SocialNetPerfThreadState *state);
  std::unique_ptr<FollowReq> gen_follow_req(SocialNetPerfThreadState *state);
  std::string random_string(uint32_t len, SocialNetPerfThreadState *state);
};

}  // namespace social_network
