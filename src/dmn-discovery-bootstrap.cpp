/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-discovery-bootstrap.cpp
 * @brief Implementation of the discovery bootstrap helpers declared in
 * dmn-discovery-bootstrap.hpp.
 *
 * Layer: see the Architecture section of the paired header. The full
 * stack is indexed in include/dmn-discovery.hpp.
 */

#include "dmn-discovery-bootstrap.hpp"

#include <algorithm>
#include <cctype>
#include <new>
#include <string>
#include <thread>

namespace dmn {

namespace {

constexpr std::size_t kTxtKeyMaxBytes{63};
constexpr std::size_t kTxtEntryMaxBytes{255};
constexpr std::chrono::milliseconds kPollInterval{20};

[[nodiscard]] Dmn_DiscoveryError invalidArgument(std::string detail) {
  return {Dmn_DiscoveryErrorKind::InvalidArgument, std::move(detail), {}, {}};
}

[[nodiscard]] bool isTxtKeyByte(unsigned char byte) {
  return byte >= 0x20 && byte <= 0x7e && byte != '=';
}

[[nodiscard]] std::string_view txtKeyOf(const Dmn_DiscoveryTxtEntry &entry) {
  const auto *bytes{reinterpret_cast<const char *>(entry.data())};
  const std::string_view text{bytes, entry.size()};
  const auto equals{text.find('=')};

  return text.substr(0, equals);
}

[[nodiscard]] bool txtKeyEquals(std::string_view lhs, std::string_view rhs) {
  return lhs.size() == rhs.size() &&
         std::equal(lhs.begin(), lhs.end(), rhs.begin(), [](char a, char b) {
           return std::tolower(static_cast<unsigned char>(a)) ==
                  std::tolower(static_cast<unsigned char>(b));
         });
}

[[nodiscard]] Dmn_DiscoveryResult
validateBootstrapRequest(const Dmn_DiscoveryBootstrapRequest &request) {
  if (request.service_type.empty()) {
    return std::unexpected{invalidArgument("empty bootstrap service type")};
  }

  if (request.timeout <= std::chrono::milliseconds::zero()) {
    return std::unexpected{
        invalidArgument("bootstrap timeout must be positive")};
  }

  if (!request.txt_key.empty()) {
    if (auto valid{validateDiscoveryTxtKey(request.txt_key)}; !valid) {
      return std::unexpected{std::move(valid).error()};
    }
  }

  if (request.address_families.empty()) {
    return std::unexpected{
        invalidArgument("bootstrap requires an address family")};
  }

  return {};
}

[[nodiscard]] bool isUsableSrv(const Dmn_DiscoveryCandidate &candidate) {
  return candidate.srv && candidate.srv->port != 0 &&
         candidate.srv->target != ".";
}

[[nodiscard]] bool
matchesBootstrap(const Dmn_DiscoveryCandidate &candidate,
                 const Dmn_DiscoveryBootstrapRequest &request) {
  if (!request.instance.empty() && candidate.key.instance != request.instance) {
    return false;
  }

  if (request.interface_index &&
      candidate.key.interface_index != request.interface_index) {
    return false;
  }

  if (!isUsableSrv(candidate)) {
    return false;
  }

  return request.txt_key.empty() ||
         candidate.txt_state == Dmn_DiscoveryTxtState::Present;
}

} // namespace

Dmn_DiscoveryResult validateDiscoveryTxtKey(std::string_view key) try {
  if (key.empty() || key.size() > kTxtKeyMaxBytes) {
    return std::unexpected{invalidArgument("TXT key must be 1-63 bytes")};
  }

  if (!std::ranges::all_of(key, [](char byte) {
        return isTxtKeyByte(static_cast<unsigned char>(byte));
      })) {
    return std::unexpected{
        invalidArgument("TXT key must be printable ASCII without '='")};
  }

  return {};
} catch (const std::bad_alloc &) {
  return std::unexpected{Dmn_DiscoveryError{
      Dmn_DiscoveryErrorKind::ResourceLimit, "out of memory", {}, {}}};
}

Dmn_DiscoveryValueResult<Dmn_DiscoveryTxtEntry>
encodeDiscoveryTxtEntry(std::string_view key, std::string_view value) try {
  if (auto valid{validateDiscoveryTxtKey(key)}; !valid) {
    return std::unexpected{std::move(valid).error()};
  }

  if (key.size() + 1 + value.size() > kTxtEntryMaxBytes) {
    return std::unexpected{
        invalidArgument("TXT entry exceeds the 255-byte string limit")};
  }

  Dmn_DiscoveryTxtEntry entry{};
  entry.reserve(key.size() + 1 + value.size());
  entry.insert(entry.end(), key.begin(), key.end());
  entry.push_back(static_cast<std::uint8_t>('='));
  entry.insert(entry.end(), value.begin(), value.end());

  return entry;
} catch (const std::bad_alloc &) {
  return std::unexpected{Dmn_DiscoveryError{
      Dmn_DiscoveryErrorKind::ResourceLimit, "out of memory", {}, {}}};
}

Dmn_DiscoveryResult validateDiscoveryTxtEntries(
    const std::vector<Dmn_DiscoveryTxtEntry> &entries) try {
  std::vector<std::string_view> seen{};
  seen.reserve(entries.size());
  for (const auto &entry : entries) {
    if (entry.empty() || entry.size() > kTxtEntryMaxBytes) {
      return std::unexpected{invalidArgument("TXT entry must be 1-255 bytes")};
    }

    const auto key{txtKeyOf(entry)};
    if (auto valid{validateDiscoveryTxtKey(key)}; !valid) {
      return std::unexpected{std::move(valid).error()};
    }

    if (std::ranges::any_of(seen, [&](std::string_view prior) {
          return txtKeyEquals(prior, key);
        })) {
      return std::unexpected{
          invalidArgument("duplicate TXT key: " + std::string{key})};
    }

    seen.push_back(key);
  }

  return {};
} catch (const std::bad_alloc &) {
  return std::unexpected{Dmn_DiscoveryError{
      Dmn_DiscoveryErrorKind::ResourceLimit, "out of memory", {}, {}}};
}

Dmn_DiscoveryValueResult<std::optional<std::string>>
extractDiscoveryTxtValue(const Dmn_DiscoveryCandidate &candidate,
                         std::string_view key) try {
  if (auto valid{validateDiscoveryTxtKey(key)}; !valid) {
    return std::unexpected{std::move(valid).error()};
  }

  if (candidate.txt_state != Dmn_DiscoveryTxtState::Present) {
    return std::optional<std::string>{};
  }

  for (const auto &entry : candidate.txt) {
    if (!txtKeyEquals(txtKeyOf(entry), key)) {
      continue;
    }

    const auto *bytes{reinterpret_cast<const char *>(entry.data())};
    const std::string_view text{bytes, entry.size()};
    const auto equals{text.find('=')};
    if (equals == std::string_view::npos) {
      return std::optional<std::string>{std::string{}};
    }

    return std::optional<std::string>{std::string{text.substr(equals + 1)}};
  }

  return std::optional<std::string>{};
} catch (const std::bad_alloc &) {
  return std::unexpected{Dmn_DiscoveryError{
      Dmn_DiscoveryErrorKind::ResourceLimit, "out of memory", {}, {}}};
}

Dmn_DiscoveryResult validateBootstrapEndpoint(std::string_view endpoint) try {
  if (endpoint.empty()) {
    return std::unexpected{invalidArgument("empty bootstrap endpoint")};
  }

  std::string_view host{};
  std::string_view port{};
  if (endpoint.front() == '[') {
    const auto closing{endpoint.find(']')};
    if (closing == std::string_view::npos || closing + 1 >= endpoint.size() ||
        endpoint[closing + 1] != ':') {
      return std::unexpected{
          invalidArgument("malformed bracketed bootstrap endpoint")};
    }

    host = endpoint.substr(1, closing - 1);
    port = endpoint.substr(closing + 2);
  } else {
    const auto separator{endpoint.rfind(':')};
    if (separator == std::string_view::npos) {
      return std::unexpected{
          invalidArgument("bootstrap endpoint requires a port")};
    }

    host = endpoint.substr(0, separator);
    port = endpoint.substr(separator + 1);
    if (host.find(':') != std::string_view::npos) {
      return std::unexpected{
          invalidArgument("IPv6 bootstrap endpoints require brackets")};
    }
  }

  const auto badHostByte{
      [](unsigned char byte) { return byte <= 0x20 || byte == 0x7f; }};
  if (host.empty() || std::ranges::any_of(host, [&](char byte) {
        return badHostByte(static_cast<unsigned char>(byte));
      })) {
    return std::unexpected{invalidArgument("invalid bootstrap endpoint host")};
  }

  if (port.empty() || !std::ranges::all_of(port, [](char byte) {
        return std::isdigit(static_cast<unsigned char>(byte)) != 0;
      })) {
    return std::unexpected{invalidArgument("invalid bootstrap endpoint port")};
  }

  const auto number{std::stoul(std::string{port})};
  if (number == 0 || number > 65535) {
    return std::unexpected{
        invalidArgument("bootstrap endpoint port out of range")};
  }

  return {};
} catch (const std::bad_alloc &) {
  return std::unexpected{Dmn_DiscoveryError{
      Dmn_DiscoveryErrorKind::ResourceLimit, "out of memory", {}, {}}};
} catch (const std::out_of_range &) {
  return std::unexpected{
      invalidArgument("bootstrap endpoint port out of range")};
}

Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
resolveFirstDiscoveryBootstrap(Dmn_DiscoveryClient &client,
                               const Dmn_DiscoveryBootstrapRequest &request) {
  if (auto valid{validateBootstrapRequest(request)}; !valid) {
    return std::unexpected{std::move(valid).error()};
  }

  Dmn_DiscoveryQuery query{};
  query.service_type = request.service_type;
  query.domain = request.domain;
  query.interface_index = request.interface_index;
  query.address_families = request.address_families;

  auto browser{client.browse(std::move(query), [](Dmn_DiscoveryEvent) {})};
  if (!browser) {
    return std::unexpected{std::move(browser).error()};
  }

  auto result{detail::pollFirstDiscoveryBootstrap(
      request, [&] { return (*browser)->snapshot(); },
      [](std::chrono::milliseconds duration) {
        std::this_thread::sleep_for(duration);
      })};

  static_cast<void>((*browser)->stop());

  return result;
}

Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
resolveFirstDiscoveryBootstrap(const Dmn_DiscoveryBootstrapRequest &request) {
  // Validate before touching any backend so invalid input fails identically
  // with or without a running daemon.
  if (auto valid{validateBootstrapRequest(request)}; !valid) {
    return std::unexpected{std::move(valid).error()};
  }

  auto client{Dmn_DiscoveryClient::create()};
  if (!client) {
    return std::unexpected{std::move(client).error()};
  }

  auto result{resolveFirstDiscoveryBootstrap(**client, request)};
  static_cast<void>((*client)->shutdown());

  return result;
}

namespace detail {

Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
pollFirstDiscoveryBootstrap(
    const Dmn_DiscoveryBootstrapRequest &request,
    const DiscoveryBootstrapPoll &poll,
    const std::function<void(std::chrono::milliseconds)> &sleep) {
  if (auto valid{validateBootstrapRequest(request)}; !valid) {
    return std::unexpected{std::move(valid).error()};
  }

  const auto deadline{std::chrono::steady_clock::now() + request.timeout};
  while (true) {
    auto snapshot{poll()};
    if (!snapshot) {
      return std::unexpected{std::move(snapshot).error()};
    }

    if (snapshot->error) {
      return std::unexpected{*std::move(snapshot->error)};
    }

    for (const auto &candidate : snapshot->candidates) {
      if (!matchesBootstrap(candidate, request)) {
        continue;
      }

      Dmn_DiscoveryBootstrapResult result{};
      result.candidate = candidate;
      if (!request.txt_key.empty()) {
        auto value{extractDiscoveryTxtValue(candidate, request.txt_key)};
        if (!value) {
          return std::unexpected{std::move(value).error()};
        }

        result.value = std::move(*value);
      }

      return result;
    }

    const auto remaining{deadline - std::chrono::steady_clock::now()};
    if (remaining <= std::chrono::milliseconds::zero()) {
      return std::unexpected{
          Dmn_DiscoveryError{Dmn_DiscoveryErrorKind::Resolution,
                             "no fully resolved candidate before the deadline",
                             {},
                             {}}};
    }

    sleep(std::min(
        kPollInterval,
        std::chrono::duration_cast<std::chrono::milliseconds>(remaining)));
  }
}

} // namespace detail

} // namespace dmn
