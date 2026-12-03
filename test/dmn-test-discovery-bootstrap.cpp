/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-test-discovery-bootstrap.cpp
 * @brief Deterministic tests for the discovery bootstrap helpers.
 */

#include "dmn-discovery-bootstrap.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

dmn::Dmn_DiscoveryTxtEntry entry(std::string_view text) {
  return {text.begin(), text.end()};
}

dmn::Dmn_DiscoveryCandidate resolvedCandidate(std::string instance,
                                              std::string target,
                                              std::uint16_t port,
                                              std::vector<std::string> txt) {
  dmn::Dmn_DiscoveryCandidate candidate{};
  candidate.key.instance = std::move(instance);
  candidate.key.service_type = "_dmntest._tcp";
  candidate.key.domain = "local.";
  candidate.record_state = dmn::Dmn_DiscoveryRecordState::Monitoring;
  candidate.srv = dmn::Dmn_DiscoverySrvRecord{0, 0, port, std::move(target)};
  candidate.hostname = candidate.srv->target;
  candidate.txt_state = dmn::Dmn_DiscoveryTxtState::Present;
  for (const auto &text : txt) {
    candidate.txt.push_back(entry(text));
  }

  return candidate;
}

dmn::Dmn_DiscoveryBootstrapRequest request() {
  dmn::Dmn_DiscoveryBootstrapRequest result{};
  result.service_type = "_dmntest._tcp";
  result.txt_key = "bootstrap";
  result.timeout = 200ms;

  return result;
}

} // namespace

TEST(DmnDiscoveryBootstrapTest, ValidatesTxtKeyBoundaries) {
  EXPECT_TRUE(dmn::validateDiscoveryTxtKey("a"));
  EXPECT_TRUE(dmn::validateDiscoveryTxtKey(std::string(63, 'k')));
  EXPECT_TRUE(dmn::validateDiscoveryTxtKey("bootstrap-1.x"));

  const auto emptyKey{dmn::validateDiscoveryTxtKey("")};
  ASSERT_FALSE(emptyKey);
  EXPECT_EQ(emptyKey.error().kind,
            dmn::Dmn_DiscoveryErrorKind::InvalidArgument);

  EXPECT_FALSE(dmn::validateDiscoveryTxtKey(std::string(64, 'k')));
  EXPECT_FALSE(dmn::validateDiscoveryTxtKey("has=equals"));
  EXPECT_FALSE(dmn::validateDiscoveryTxtKey("has space\ty"));
  EXPECT_FALSE(dmn::validateDiscoveryTxtKey(std::string{"bad\0key", 7}));
}

TEST(DmnDiscoveryBootstrapTest, EncodesTxtEntryWithSizeLimit) {
  const auto encoded{dmn::encodeDiscoveryTxtEntry("bootstrap", "h:1")};
  ASSERT_TRUE(encoded);
  EXPECT_EQ(std::string(encoded->begin(), encoded->end()), "bootstrap=h:1");

  const auto emptyValue{dmn::encodeDiscoveryTxtEntry("flag", "")};
  ASSERT_TRUE(emptyValue);
  EXPECT_EQ(std::string(emptyValue->begin(), emptyValue->end()), "flag=");

  const auto maxKey{std::string(63, 'k')};
  const auto maxValue{std::string(255 - 63 - 1, 'v')};
  EXPECT_TRUE(dmn::encodeDiscoveryTxtEntry(maxKey, maxValue));

  const auto oversized{dmn::encodeDiscoveryTxtEntry(maxKey, maxValue + "v")};
  ASSERT_FALSE(oversized);
  EXPECT_EQ(oversized.error().kind,
            dmn::Dmn_DiscoveryErrorKind::InvalidArgument);

  EXPECT_FALSE(dmn::encodeDiscoveryTxtEntry("bad=key", "v"));
}

TEST(DmnDiscoveryBootstrapTest, ValidatesTxtEntryLists) {
  EXPECT_TRUE(dmn::validateDiscoveryTxtEntries({}));
  EXPECT_TRUE(dmn::validateDiscoveryTxtEntries(
      {entry("bootstrap=127.0.0.1:9092"), entry("version=1")}));

  EXPECT_TRUE(dmn::validateDiscoveryTxtEntries({entry("flag")}));

  EXPECT_FALSE(dmn::validateDiscoveryTxtEntries({entry("")}));
  EXPECT_FALSE(dmn::validateDiscoveryTxtEntries({entry("=v")}));
  EXPECT_FALSE(dmn::validateDiscoveryTxtEntries({entry("k=v"), entry("K=w")}));
  EXPECT_FALSE(
      dmn::validateDiscoveryTxtEntries({entry(std::string(256, 'x'))}));
}

TEST(DmnDiscoveryBootstrapTest, ExtractsFirstMatchingTxtValue) {
  const auto candidate{resolvedCandidate(
      "agent", "agent.local.", 9092,
      {"version=1", "bootstrap=127.0.0.1:9092", "Bootstrap=ignored"})};

  const auto value{dmn::extractDiscoveryTxtValue(candidate, "bootstrap")};
  ASSERT_TRUE(value);
  ASSERT_TRUE(*value);
  EXPECT_EQ(**value, "127.0.0.1:9092");

  const auto missing{dmn::extractDiscoveryTxtValue(candidate, "missing")};
  ASSERT_TRUE(missing);
  EXPECT_FALSE(*missing);

  const auto invalid{dmn::extractDiscoveryTxtValue(candidate, "bad=key")};
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().kind, dmn::Dmn_DiscoveryErrorKind::InvalidArgument);
}

TEST(DmnDiscoveryBootstrapTest, ExtractTreatsBareKeyAsEmptyValue) {
  const auto candidate{resolvedCandidate("agent", "agent.local.", 1, {"flag"})};
  const auto value{dmn::extractDiscoveryTxtValue(candidate, "FLAG")};
  ASSERT_TRUE(value);
  ASSERT_TRUE(*value);
  EXPECT_TRUE((*value)->empty());
}

TEST(DmnDiscoveryBootstrapTest, ExtractRequiresPresentTxt) {
  auto candidate{
      resolvedCandidate("agent", "agent.local.", 1, {"bootstrap=x"})};
  candidate.txt_state = dmn::Dmn_DiscoveryTxtState::Unknown;
  candidate.txt.clear();

  const auto value{dmn::extractDiscoveryTxtValue(candidate, "bootstrap")};
  ASSERT_TRUE(value);
  EXPECT_FALSE(*value);
}

TEST(DmnDiscoveryBootstrapTest, ValidatesBootstrapEndpoints) {
  EXPECT_TRUE(dmn::validateBootstrapEndpoint("127.0.0.1:9092"));
  EXPECT_TRUE(dmn::validateBootstrapEndpoint("broker.local:443"));
  EXPECT_TRUE(dmn::validateBootstrapEndpoint("[::1]:9092"));
  EXPECT_TRUE(dmn::validateBootstrapEndpoint("h:1"));
  EXPECT_TRUE(dmn::validateBootstrapEndpoint("h:65535"));

  EXPECT_FALSE(dmn::validateBootstrapEndpoint(""));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("host-only"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint(":9092"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("host:"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("host:0"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("host:65536"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("host:notaport"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("has space:80"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("unclosed[::1:9092"));
  EXPECT_FALSE(dmn::validateBootstrapEndpoint("[::1]"));
}

TEST(DmnDiscoveryBootstrapTest, PollRejectsInvalidRequests) {
  const dmn::detail::DiscoveryBootstrapPoll poll{
      [] { return dmn::Dmn_DiscoverySnapshot{}; }};
  const std::function<void(std::chrono::milliseconds)> sleep{[](auto) {}};

  auto badTimeout{request()};
  badTimeout.timeout = 0ms;
  const auto noTime{
      dmn::detail::pollFirstDiscoveryBootstrap(badTimeout, poll, sleep)};
  ASSERT_FALSE(noTime);
  EXPECT_EQ(noTime.error().kind, dmn::Dmn_DiscoveryErrorKind::InvalidArgument);

  auto badType{request()};
  badType.service_type.clear();
  EXPECT_FALSE(dmn::detail::pollFirstDiscoveryBootstrap(badType, poll, sleep));

  auto badKey{request()};
  badKey.txt_key = "bad=key";
  EXPECT_FALSE(dmn::detail::pollFirstDiscoveryBootstrap(badKey, poll, sleep));

  auto badFamilies{request()};
  badFamilies.address_families.clear();
  EXPECT_FALSE(
      dmn::detail::pollFirstDiscoveryBootstrap(badFamilies, poll, sleep));
}

TEST(DmnDiscoveryBootstrapTest, PollReturnsFirstFullyResolvedCandidate) {
  auto partial{resolvedCandidate("partial", "partial.local.", 0, {})};
  partial.srv.reset();
  partial.txt_state = dmn::Dmn_DiscoveryTxtState::Unknown;

  auto ready{resolvedCandidate("ready", "ready.local.", 9092,
                               {"bootstrap=10.0.0.2:9092"})};

  std::size_t polls{0};
  const auto result{dmn::detail::pollFirstDiscoveryBootstrap(
      request(),
      [&]() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        ++polls;
        dmn::Dmn_DiscoverySnapshot snapshot{};
        snapshot.candidates = {partial, ready};

        return snapshot;
      },
      [](std::chrono::milliseconds) { FAIL() << "no sleep before a match"; })};

  ASSERT_TRUE(result) << result.error().detail;
  EXPECT_EQ(polls, 1U);
  EXPECT_EQ(result->candidate.key.instance, "ready");
  ASSERT_TRUE(result->value);
  EXPECT_EQ(*result->value, "10.0.0.2:9092");
}

TEST(DmnDiscoveryBootstrapTest, PollWaitsForFullResolutionThenTimesOut) {
  std::size_t polls{0};
  std::vector<std::chrono::milliseconds> sleeps;
  auto tickingRequest{request()};
  tickingRequest.timeout = 100ms;

  const auto result{dmn::detail::pollFirstDiscoveryBootstrap(
      tickingRequest,
      [&]() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        ++polls;

        dmn::Dmn_DiscoverySnapshot snapshot{};
        if (polls < 3) {
          auto partial{resolvedCandidate("partial", "partial.local.", 0, {})};
          partial.srv.reset();
          snapshot.candidates = {std::move(partial)};
        } else {
          snapshot.candidates = {resolvedCandidate("ready", "ready.local.",
                                                   8080, {"bootstrap=h:8080"})};
        }

        return snapshot;
      },
      [&](std::chrono::milliseconds duration) { sleeps.push_back(duration); })};

  ASSERT_TRUE(result) << result.error().detail;
  EXPECT_EQ(polls, 3U);
  ASSERT_EQ(sleeps.size(), 2U);
  for (const auto duration : sleeps) {
    EXPECT_GT(duration, 0ms);
    EXPECT_LE(duration, 20ms);
  }

  const auto timedOut{dmn::detail::pollFirstDiscoveryBootstrap(
      tickingRequest,
      []() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        return dmn::Dmn_DiscoverySnapshot{};
      },
      [](std::chrono::milliseconds) { std::this_thread::yield(); })};
  ASSERT_FALSE(timedOut);
  EXPECT_EQ(timedOut.error().kind, dmn::Dmn_DiscoveryErrorKind::Resolution);
}

TEST(DmnDiscoveryBootstrapTest, PollPropagatesProviderAndBrowserFailures) {
  const auto providerFailure{dmn::detail::pollFirstDiscoveryBootstrap(
      request(),
      []() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        return std::unexpected{dmn::Dmn_DiscoveryError{
            dmn::Dmn_DiscoveryErrorKind::BackendUnavailable,
            "daemon gone",
            {},
            {}}};
      },
      [](std::chrono::milliseconds) {})};
  ASSERT_FALSE(providerFailure);
  EXPECT_EQ(providerFailure.error().kind,
            dmn::Dmn_DiscoveryErrorKind::BackendUnavailable);

  const auto browserFailure{dmn::detail::pollFirstDiscoveryBootstrap(
      request(),
      []() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        dmn::Dmn_DiscoverySnapshot snapshot{};
        snapshot.state = dmn::Dmn_DiscoveryBrowserState::Failed;
        snapshot.error = dmn::Dmn_DiscoveryError{
            dmn::Dmn_DiscoveryErrorKind::Internal, "browse failed", {}, {}};

        return snapshot;
      },
      [](std::chrono::milliseconds) {})};
  ASSERT_FALSE(browserFailure);
  EXPECT_EQ(browserFailure.error().kind, dmn::Dmn_DiscoveryErrorKind::Internal);
}

TEST(DmnDiscoveryBootstrapTest, PollMatchesRequestedInstanceExactly) {
  auto instanceRequest{request()};
  instanceRequest.instance = "wanted";

  std::size_t polls{0};
  const auto result{dmn::detail::pollFirstDiscoveryBootstrap(
      instanceRequest,
      [&]() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        ++polls;
        dmn::Dmn_DiscoverySnapshot snapshot{};
        if (polls < 2) {
          snapshot.candidates = {resolvedCandidate("other", "other.local.",
                                                   9092, {"bootstrap=bad:1"})};
        } else {
          snapshot.candidates = {resolvedCandidate("other", "other.local.",
                                                   9092, {"bootstrap=bad:1"}),
                                 resolvedCandidate("wanted", "wanted.local.",
                                                   9092, {"bootstrap=good:2"})};
        }

        return snapshot;
      },
      [](std::chrono::milliseconds) {})};

  ASSERT_TRUE(result) << result.error().detail;
  EXPECT_EQ(polls, 2U);
  EXPECT_EQ(result->candidate.key.instance, "wanted");
  ASSERT_TRUE(result->value);
  EXPECT_EQ(*result->value, "good:2");
}

TEST(DmnDiscoveryBootstrapTest, PollHonoursInterfaceAndSkipsUnusableSrv) {
  auto otherInterface{
      resolvedCandidate("other", "other.local.", 9092, {"bootstrap=bad:1"})};
  otherInterface.key.interface_index = 7;

  auto unusable{resolvedCandidate("unusable", ".", 0, {"bootstrap=bad:2"})};

  auto wanted{
      resolvedCandidate("wanted", "wanted.local.", 9092, {"bootstrap=good:3"})};
  wanted.key.interface_index = 3;

  auto interfaceRequest{request()};
  interfaceRequest.interface_index = 3;

  const auto result{dmn::detail::pollFirstDiscoveryBootstrap(
      interfaceRequest,
      [&]() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        dmn::Dmn_DiscoverySnapshot snapshot{};
        snapshot.candidates = {otherInterface, unusable, wanted};

        return snapshot;
      },
      [](std::chrono::milliseconds) {})};

  ASSERT_TRUE(result) << result.error().detail;
  EXPECT_EQ(result->candidate.key.instance, "wanted");
  ASSERT_TRUE(result->value);
  EXPECT_EQ(*result->value, "good:3");
}

TEST(DmnDiscoveryBootstrapTest, PollWithoutTxtKeySkipsExtraction) {
  auto noKeyRequest{request()};
  noKeyRequest.txt_key.clear();

  const auto result{dmn::detail::pollFirstDiscoveryBootstrap(
      noKeyRequest,
      [&]() -> dmn::Dmn_DiscoveryValueResult<dmn::Dmn_DiscoverySnapshot> {
        auto candidate{resolvedCandidate("ready", "ready.local.", 9092, {})};
        candidate.txt_state = dmn::Dmn_DiscoveryTxtState::Absent;

        dmn::Dmn_DiscoverySnapshot snapshot{};
        snapshot.candidates = {std::move(candidate)};

        return snapshot;
      },
      [](std::chrono::milliseconds) {})};

  ASSERT_TRUE(result) << result.error().detail;
  EXPECT_FALSE(result->value);
}
