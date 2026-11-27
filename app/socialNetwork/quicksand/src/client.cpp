#include <time.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <tuple>
#include <nu/sharded_service.hpp>

#include "client.hpp"

namespace social_network {

std::atomic<int> client_tids;
// Timeline reads served and posts they returned, to check the read size.
std::atomic<uint64_t> tl_reads, tl_posts;

static void count_read(const std::vector<Post> &posts) {
  tl_reads++;
  tl_posts += posts.size();
}

Client::SocialNetPerfThreadState::SocialNetPerfThreadState(
    uint32_t num_nodes, const nu::ShardedStatelessService<BackEndService> &s,
    States *states, nu::Proclet<BackEndService> *entry,
    const BenchConfig &cfg, const std::vector<double> *zipf_cdf,
    const std::vector<uint32_t> *zipf_users)
    : service(s),
      states(states),
      entry(entry),
      gen(++client_tids),
      dist_1_100(1, 100),
      dist_1_numusers(1, num_nodes),
      dist_0_charsetsize(0, std::size(kCharSet) - 2),
      dist_0_maxnummentions(0, kMaxNumMentionsPerText),
      dist_0_maxnumurls(0, kMaxNumUrlsPerText),
      dist_0_maxnummedias(0, kMaxNumMediasPerText),
      dist_0_maxint64(0, std::numeric_limits<int64_t>::max()),
      dist_tl_start(cfg.tl_start_lo, cfg.tl_start_hi),
      dist_0_1(0, 1),
      zipf_cdf(zipf_cdf),
      zipf_users(zipf_users) {}

int64_t Client::SocialNetPerfThreadState::pick_user() {
  if (!zipf_cdf) return dist_1_numusers(gen);
  auto it = std::lower_bound(zipf_cdf->begin(), zipf_cdf->end(), dist_0_1(gen));
  auto rank = std::min<size_t>(it - zipf_cdf->begin(), zipf_cdf->size() - 1);
  return (*zipf_users)[rank];
}

Client::Client(uint32_t num_nodes, States states, BenchConfig cfg,
               nu::Proclet<BackEndService> entry, bool use_entry)
    : num_nodes_(num_nodes),
      cfg_(std::move(cfg)),
      states_(states),
      service_(nu::make_sharded_stateless_service<BackEndService>(
          std::move(states))),
      entry_(std::move(entry)),
      use_entry_(use_entry) {
  if (cfg_.zipf > 0) {
    zipf_cdf_.resize(num_nodes_);
    double sum = 0;
    for (uint32_t r = 0; r < num_nodes_; r++)
      zipf_cdf_[r] = sum += 1 / std::pow(r + 1, cfg_.zipf);
    for (auto &c : zipf_cdf_) c /= sum;
    zipf_users_.resize(num_nodes_);
    std::iota(zipf_users_.begin(), zipf_users_.end(), 1);
    std::shuffle(zipf_users_.begin(), zipf_users_.end(), std::mt19937(42));
  }
  std::cout << "client: timeline reads of " << cfg_.tl_count
            << " posts from [" << cfg_.tl_start_lo << ", " << cfg_.tl_start_hi
            << "], users " << (cfg_.zipf > 0 ? "zipf " : "uniform")
            << (cfg_.zipf > 0 ? std::to_string(cfg_.zipf) : "") << std::endl;
}

static uint64_t realtime_us() {
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

void Client::bench() {
  if (!cfg_.go_file.empty()) {
    std::cout << "client ready, waiting for " << cfg_.go_file << std::endl;
    while (!std::filesystem::exists(cfg_.go_file)) {
      timer_sleep(100 * 1000);
    }
  }
  std::cout << "benching..." << std::endl;

  nu::RuntimeSlabGuard g;

  nu::Perf perf(*this);
  auto duration_us = cfg_.duration_s * nu::kOneSecond;
  auto warmup_us = nu::kOneSecond;
  for (size_t i = 0; i < cfg_.step_at_s.size(); i++) {
    perf.add_rate_step(cfg_.step_at_s[i] * nu::kOneSecond, cfg_.step_mops[i]);
  }
  perf.run(kNumThreads, cfg_.mops, duration_us, warmup_us, nu::kOneSecond);
  // Trace::absl_start_us is microtime(); this maps it to wall-clock time.
  auto realtime_minus_microtime_us = realtime_us() - microtime();
  std::cout << "real_mops, avg_lat, 50th_lat, 90th_lat, 95th_lat, 99th_lat, "
               "99.9th_lat"
            << std::endl;
  std::cout << perf.get_real_mops() << " " << perf.get_average_lat() << " "
            << perf.get_nth_lat(50) << " " << perf.get_nth_lat(90) << " "
            << perf.get_nth_lat(95) << " " << perf.get_nth_lat(99) << " "
            << perf.get_nth_lat(99.9) << std::endl;
  // Columns: wall-clock window start (us), offset into the run (us), latency.
  for (auto [nth, interval_us, name] :
       {std::tuple{99.0, kTimeSeriesIntervalUs, "timeseries"},
        std::tuple{99.9, kTimeSeriesIntervalUs, "timeseries_999"},
        std::tuple{99.9, 10 * kTimeSeriesIntervalUs, "timeseries_999_100ms"},
        std::tuple{99.0, 10 * kTimeSeriesIntervalUs, "timeseries_99_100ms"},
        std::tuple{50.0, 10 * kTimeSeriesIntervalUs, "timeseries_50_100ms"}}) {
    auto timeseries_vec = perf.get_timeseries_nth_lats(interval_us, nth);
    std::ofstream ofs(cfg_.out_prefix + name);
    for (auto [absl_us, us, lat] : timeseries_vec) {
      ofs << absl_us + realtime_minus_microtime_us << " " << us << " " << lat
          << std::endl;
    }
  }
  if (tl_reads) {
    std::cout << "client: " << tl_reads << " timeline reads returned "
              << double(tl_posts) / tl_reads << " posts on average"
              << std::endl;
  }
  std::cout << "client done" << std::endl;
}

std::unique_ptr<nu::PerfThreadState> Client::create_thread_state() {
  return std::make_unique<SocialNetPerfThreadState>(
      num_nodes_, service_, &states_, use_entry_ ? &entry_ : nullptr, cfg_,
      cfg_.zipf > 0 ? &zipf_cdf_ : nullptr,
      &zipf_users_);
}

std::unique_ptr<nu::PerfRequest> Client::gen_req(
    nu::PerfThreadState *perf_state) {
  auto *state = reinterpret_cast<SocialNetPerfThreadState *>(perf_state);

  auto rand_int = (state->dist_1_100)(state->gen);
  if (rand_int <= cfg_.mix[0]) {
    return gen_user_timeline_req(state);
  }
  rand_int -= cfg_.mix[0];
  if (rand_int <= cfg_.mix[1]) {
    return gen_home_timeline_req(state);
  }
  rand_int -= cfg_.mix[1];
  if (rand_int <= cfg_.mix[2]) {
    return gen_compose_post_req(state);
  }
  rand_int -= cfg_.mix[2];
  if (rand_int <= cfg_.mix[3]) {
    return gen_remove_posts_req(state);
  }
  return gen_follow_req(state);
}

bool Client::serve_req(nu::PerfThreadState *perf_state,
                       const nu::PerfRequest *perf_req) {
  try {
    auto *state = reinterpret_cast<SocialNetPerfThreadState *>(perf_state);
    auto call = [state](auto fn, auto &&...args) {
      if (state->entry) {
        return state->entry->run(fn, std::forward<decltype(args)>(args)...);
      }
      return state->service.run(fn, std::forward<decltype(args)>(args)...);
    };
    auto *user_timeline_req =
        dynamic_cast<const UserTimelineRequest *>(perf_req);
    if (user_timeline_req && state->states->hybrid) {
      count_read(read_post_timeline(
          state->states->userid_to_usertimeline_posts,
          user_timeline_req->user_id, user_timeline_req->start,
          user_timeline_req->stop));
      return true;
    }
    if (user_timeline_req) {
      count_read(call(&BackEndService::ReadUserTimeline,
                      user_timeline_req->user_id, user_timeline_req->start,
                      user_timeline_req->stop));
      return true;
    }
    auto *home_timeline_req =
        dynamic_cast<const HomeTimelineRequest *>(perf_req);
    if (home_timeline_req && state->states->hybrid) {
      count_read(read_post_timeline(
          state->states->userid_to_hometimeline_posts,
          home_timeline_req->user_id, home_timeline_req->start,
          home_timeline_req->stop));
      return true;
    }
    if (home_timeline_req) {
      count_read(call(&BackEndService::ReadHomeTimeline,
                      home_timeline_req->user_id, home_timeline_req->start,
                      home_timeline_req->stop));
      return true;
    }
    auto *compose_post_req = dynamic_cast<const ComposePostRequest *>(perf_req);
    if (compose_post_req) {
      call(&BackEndService::ComposePost, compose_post_req->username,
           compose_post_req->user_id, compose_post_req->text,
           compose_post_req->media_ids, compose_post_req->media_types,
           compose_post_req->post_type);
      return true;
    }
    auto *remove_posts_req = dynamic_cast<const RemovePostsRequest *>(perf_req);
    if (remove_posts_req) {
      call(&BackEndService::RemovePosts, remove_posts_req->user_id,
           remove_posts_req->start, remove_posts_req->stop);
      return true;
    }
    auto *follow_req = dynamic_cast<const FollowReq *>(perf_req);
    if (follow_req) {
      call(&BackEndService::Follow, follow_req->user_id,
           follow_req->followee_id);
      return true;
    }
  } catch (...) {
    return false;
  }
  return true;
}

std::unique_ptr<UserTimelineRequest> Client::gen_user_timeline_req(
    SocialNetPerfThreadState *state) {
  auto *user_timeline_req = new UserTimelineRequest();
  user_timeline_req->user_id = state->pick_user();
  user_timeline_req->start = (state->dist_tl_start)(state->gen);
  user_timeline_req->stop = user_timeline_req->start + cfg_.tl_count;
  return std::unique_ptr<UserTimelineRequest>(user_timeline_req);
}

std::unique_ptr<HomeTimelineRequest> Client::gen_home_timeline_req(
    SocialNetPerfThreadState *state) {
  auto *home_timeline_req = new HomeTimelineRequest();
  home_timeline_req->user_id = state->pick_user();
  home_timeline_req->start = (state->dist_tl_start)(state->gen);
  home_timeline_req->stop = home_timeline_req->start + cfg_.tl_count;
  return std::unique_ptr<HomeTimelineRequest>(home_timeline_req);
}

std::unique_ptr<ComposePostRequest> Client::gen_compose_post_req(
    SocialNetPerfThreadState *state) {
  auto *compose_post_req = new ComposePostRequest();
  compose_post_req->user_id = (state->dist_1_numusers)(state->gen);
  compose_post_req->username =
      std::string("username_") + std::to_string(compose_post_req->user_id);
  compose_post_req->text = random_string(kTextLen, state);
  auto num_user_mentions = (state->dist_0_maxnummentions)(state->gen);
  for (uint32_t i = 0; i < num_user_mentions; i++) {
    auto mentioned_id = (state->dist_1_numusers)(state->gen);
    compose_post_req->text += " @username_" + std::to_string(mentioned_id);
  }
  auto num_urls = (state->dist_0_maxnumurls)(state->gen);
  for (uint32_t i = 0; i < num_urls; i++) {
    compose_post_req->text += " http://" + random_string(kUrlLen, state);
  }
  auto num_medias = (state->dist_0_maxnummedias)(state->gen);
  for (uint32_t i = 0; i < num_medias; i++) {
    compose_post_req->media_ids.emplace_back(
        (state->dist_0_maxint64)(state->gen));
    compose_post_req->media_types.push_back("png");
  }
  compose_post_req->post_type = social_network::PostType::POST;
  return std::unique_ptr<ComposePostRequest>(compose_post_req);
}

std::unique_ptr<RemovePostsRequest> Client::gen_remove_posts_req(
    SocialNetPerfThreadState *state) {
  auto *remove_posts_req = new RemovePostsRequest();
  remove_posts_req->user_id = (state->dist_1_numusers)(state->gen);
  remove_posts_req->start = 0;
  remove_posts_req->stop = remove_posts_req->start + 1;
  return std::unique_ptr<RemovePostsRequest>(remove_posts_req);
}

std::unique_ptr<FollowReq> Client::gen_follow_req(
    SocialNetPerfThreadState *state) {
  auto *follow_req = new FollowReq();
  follow_req->user_id = (state->dist_1_numusers)(state->gen);
  follow_req->followee_id = (state->dist_1_numusers)(state->gen);
  return std::unique_ptr<FollowReq>(follow_req);
}

std::string Client::random_string(uint32_t len,
                                  SocialNetPerfThreadState *state) {
  std::string str = "";
  for (uint32_t i = 0; i < len; i++) {
    str += kCharSet[(state->dist_0_charsetsize)(state->gen)];
  }
  return str;
}

}  // namespace social_network
