#pragma once

#include <cereal/types/map.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/utility.hpp>
#include <cereal/types/pbds_tree.hpp>
#include <nu/sharded_ts_umap.hpp>
#include <nu/utils/farmhash.hpp>

#include "defs.hpp"
#include "utils.hpp"

namespace social_network {

struct StrHasher {
  uint64_t operator()(const std::string &str) const {
    return util::Hash64(str);
  }
};

struct I64Hasher {
  uint64_t operator()(const int64_t &id) const {
    return util::Hash64(reinterpret_cast<const char *>(&id), sizeof(int64_t));
  }
};

struct States {
  States();
  States(const States &) noexcept = default;
  States(States &&) noexcept = default;
  States &operator=(const States &) noexcept = default;
  States &operator=(States &&) noexcept = default;

  template <class Archive>
  void serialize(Archive &ar) {
    ar(username_to_userprofile_map, filename_to_data_map, short_to_extended_map,
       userid_to_hometimeline_map, userid_to_usertimeline_map,
       postid_to_post_map, userid_to_followers_map, userid_to_followees_map,
       secret, hybrid, userid_to_usertimeline_posts,
       userid_to_hometimeline_posts);
  }

  nu::ShardedTSUMap<std::string, UserProfile, StrHasher>
      username_to_userprofile_map;
  nu::ShardedTSUMap<std::string, std::string, StrHasher> filename_to_data_map;
  nu::ShardedTSUMap<std::string, std::string, StrHasher> short_to_extended_map;
  nu::ShardedTSUMap<int64_t, Timeline, I64Hasher> userid_to_hometimeline_map;
  nu::ShardedTSUMap<int64_t, Timeline, I64Hasher> userid_to_usertimeline_map;
  nu::ShardedTSUMap<int64_t, Post, I64Hasher> postid_to_post_map;
  nu::ShardedTSUMap<int64_t, std::set<int64_t>, I64Hasher>
      userid_to_followers_map;
  nu::ShardedTSUMap<int64_t, std::set<int64_t>, I64Hasher>
      userid_to_followees_map;
  std::string secret;
  // Hybrid mode (SN_HYBRID=1): posts are written into, and timeline reads
  // are served from, the two maps below; the id timelines and
  // postid_to_post_map stay empty.
  bool hybrid = false;
  nu::ShardedTSUMap<int64_t, PostTimeline, I64Hasher>
      userid_to_usertimeline_posts;
  nu::ShardedTSUMap<int64_t, PostTimeline, I64Hasher>
      userid_to_hometimeline_posts;
};

States make_states(bool hybrid = false);

// Hybrid read: posts [start, stop) of a PostTimeline, computed inside the
// shard that owns user_id.
inline std::vector<Post> read_post_timeline(
    nu::ShardedTSUMap<int64_t, PostTimeline, I64Hasher> &map, int64_t user_id,
    int start, int stop) {
  return map.apply_on(
      user_id,
      +[](std::pair<const int64_t, PostTimeline> &p, int start, int stop) {
        std::vector<Post> posts;
        int i = 0;
        for (auto it = p.second.begin(); it != p.second.end() && i < stop;
             ++it, ++i) {
          if (i >= start) posts.push_back(it->second);
        }
        return posts;
      },
      start, stop);
}

} // namespace social_network
