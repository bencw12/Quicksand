#pragma once

#include <nu/proclet.hpp>

#include "BackEndService.hpp"

namespace social_network {

class Initializer {
 public:
  Initializer(nu::Proclet<BackEndService> backend, bool compose);
  uint32_t init();

 private:
  // datasets/social-graph/<SN_GRAPH>/<SN_GRAPH>.mtx
  const std::string kDefaultGraph = "soc-delicious";
  constexpr static uint32_t kTextLen = 64;
  constexpr static uint32_t kUrlLen = 64;
  constexpr static uint32_t kMinNumPostsPerUser = 1;
  constexpr static uint32_t kMaxNumPostsPerUser = 20;
  constexpr static uint32_t kMaxNumMentionsPerText = 2;
  constexpr static uint32_t kMaxNumUrlsPerText = 2;
  constexpr static uint32_t kMaxNumMediasPerText = 2;
  constexpr static uint32_t kConcurrency = 100;
  nu::Proclet<BackEndService> backend_;
  bool compose_;  // give every user its initial posts
};

}  // namespace social_network
