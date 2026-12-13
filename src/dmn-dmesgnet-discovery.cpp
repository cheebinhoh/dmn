/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-dmesgnet-discovery.cpp
 * @brief Discovery admission and environment-trusted DMesgNet transport.
 *
 * Architecture
 * ------------
 * `Dmn_DMesgNetDiscovery` owns only validated peer/session lifecycle. Discovery
 * backends remain caller-owned and feed copied events into this coordinator.
 * The injected factory is the transport boundary: the Phase 9.1 factory
 * connects a TCP stream, applies bounded length-prefix framing, and supplies
 * one `Dmn_Io<std::string>` to `Dmn_DMesgNet`. `Dmn_DMesgNet` owns its
 * existing `Dmn_Proc` input worker; this adapter does not add another worker.
 *
 * The environment-trusted profile intentionally performs no authentication.
 * `admitAuthenticated()` applies the Phase 9.2 rule that a failed handshake
 * constructs no session. A PSK transport, when built, uses that same rule.
 * Authentication does not encrypt the DMesgNet stream.
 */

#include "dmn-dmesgnet-discovery.hpp"

#ifdef FIU_ENABLE
#include "dmn-fault-injection.hpp"
#endif

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace dmn {
namespace {

using Key = Dmn_DiscoveryServiceKey;
using Clock = std::chrono::steady_clock;

auto retriableFailure(const Dmn_DMesgNetDiscovery::FactoryError &error)
    -> bool {
  return error.transient &&
         error.reason !=
             Dmn_DMesgNetDiscovery::FactoryError::Reason::Authentication &&
         error.reason != Dmn_DMesgNetDiscovery::FactoryError::Reason::Admission;
}

auto failureDetail(const Dmn_DMesgNetDiscovery::FactoryError &error)
    -> std::string {
  switch (error.reason) {
  case Dmn_DMesgNetDiscovery::FactoryError::Reason::Authentication:
    return "authentication failed";
  case Dmn_DMesgNetDiscovery::FactoryError::Reason::Admission:
    return "admission rejected";
  default:
    return error.detail;
  }
}

auto terminalFailureKind(const Dmn_DMesgNetDiscovery::FactoryError &error,
                         bool exhausted = false)
    -> Dmn_DMesgNetDiscovery::StatusKind {
  if (exhausted) {
    return Dmn_DMesgNetDiscovery::StatusKind::RetryExhausted;
  }

  if (error.reason ==
      Dmn_DMesgNetDiscovery::FactoryError::Reason::Authentication) {
    return Dmn_DMesgNetDiscovery::StatusKind::AuthenticationFailed;
  }

  return Dmn_DMesgNetDiscovery::StatusKind::FactoryFailure;
}

auto authFactoryError(Dmn_DiscoveryAuthReason reason,
                      bool transient) -> Dmn_DMesgNetDiscovery::FactoryError {
  using Reason = Dmn_DMesgNetDiscovery::FactoryError::Reason;
  Dmn_DMesgNetDiscovery::FactoryError error;
  error.transient = transient;
  switch (reason) {
  case Dmn_DiscoveryAuthReason::Authentication:
    error.reason = Reason::Authentication;
    error.detail = "authentication failed";
    break;
  case Dmn_DiscoveryAuthReason::Admission:
    error.reason = Reason::Admission;
    error.detail = "admission rejected";
    break;
  case Dmn_DiscoveryAuthReason::Protocol:
    error.reason = Reason::Protocol;
    error.detail = "handshake protocol failure";
    break;
  case Dmn_DiscoveryAuthReason::Resource:
    error.reason = Reason::Resource;
    error.detail = "handshake resource failure";
    break;
  case Dmn_DiscoveryAuthReason::Transport:
  case Dmn_DiscoveryAuthReason::None:
    error.reason = Reason::Transport;
    error.detail =
        transient ? "handshake timed out" : "handshake transport failure";
    break;
  }

  return error;
}

Clock::time_point retryDeadline(Clock::time_point now,
                                std::chrono::milliseconds delay) {
  const auto maxDelay{std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::duration::max())};
  const auto minDelay{std::chrono::duration_cast<std::chrono::milliseconds>(
      Clock::duration::min())};
  if (delay > maxDelay) {
    return Clock::time_point::max();
  }

  if (delay < minDelay) {
    return Clock::time_point::min();
  }

  const auto duration{std::chrono::duration_cast<Clock::duration>(delay)};
  if (duration > Clock::duration::zero() &&
      now > Clock::time_point::max() - duration) {
    return Clock::time_point::max();
  }

  if (duration < Clock::duration::zero() &&
      now < Clock::time_point::min() - duration) {
    return Clock::time_point::min();
  }

  return now + duration;
}

struct KeyLess {
  bool operator()(const Key &left, const Key &right) const {
    return std::tie(left.instance, left.service_type, left.domain,
                    left.interface_index) <
           std::tie(right.instance, right.service_type, right.domain,
                    right.interface_index);
  }
};

bool sameDnsName(std::string_view left, std::string_view right) {
  if (left.ends_with('.')) {
    left.remove_suffix(1);
  }

  if (right.ends_with('.')) {
    right.remove_suffix(1);
  }

  if (left.size() != right.size()) {
    return false;
  }

  return std::ranges::equal(left, right, [](unsigned char a, unsigned char b) {
    const auto fold = [](unsigned char value) {
      return value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value;
    };

    return fold(a) == fold(b);
  });
}

std::string fingerprint(const Dmn_DiscoveryCandidate &candidate) {
  std::ostringstream stream;
  stream << candidate.key.instance << '\n' << candidate.hostname << '\n';
  if (candidate.srv) {
    stream << candidate.srv->target << ':' << candidate.srv->port;
  }

  for (const auto &entry : candidate.txt) {
    stream << '\n' << std::string(entry.begin(), entry.end());
  }

  for (const auto &address : candidate.addresses) {
    stream << '\n'
           << static_cast<int>(address.family) << ':'
           << std::string(address.bytes.begin(), address.bytes.end());
  }

  return stream.str();
}

class SocketFd {
public:
  explicit SocketFd(int fd) noexcept : m_fd{fd} {}
  ~SocketFd() {
    if (m_fd >= 0) {
      ::close(m_fd);
    }
  }

  SocketFd(const SocketFd &) = delete;
  SocketFd &operator=(const SocketFd &) = delete;
  SocketFd(SocketFd &&) = delete;
  SocketFd &operator=(SocketFd &&) = delete;

  int get() const noexcept { return m_fd; }

  int release() noexcept { return std::exchange(m_fd, -1); }

private:
  int m_fd;
};

// Dmn_Pipe is intentionally not used here: it models an in-memory queue, not
// a byte-stream socket. Dmn_DMesgNet already owns the Dmn_Proc reader, so this
// adapter only supplies the transport-specific Dmn_Io implementation.
class TcpIo final : public Dmn_Io<std::string> {
public:
  using Dmn_Io<std::string>::write;

  TcpIo(int fd, std::size_t max_frame_bytes)
      : m_fd{fd}, m_max_frame_bytes{max_frame_bytes} {}

  ~TcpIo() noexcept override { shutdown(); }

  TcpIo(const TcpIo &) = delete;
  TcpIo &operator=(const TcpIo &) = delete;

  auto read() -> std::optional<std::string> override {
    std::uint32_t networkSize{};
    if (!readExact(&networkSize, sizeof(networkSize))) {
      return std::nullopt;
    }

    const auto size = ntohl(networkSize);
    if (size > m_max_frame_bytes) {
      throw std::system_error(std::make_error_code(std::errc::message_size),
                              "Dmn_DMesgNet environment transport frame");
    }

    std::string value(size, '\0');
    if (size != 0 && !readExact(value.data(), value.size())) {
      return std::nullopt;
    }

    return value;
  }

  void write(const std::string &value) override {
    if (value.size() > m_max_frame_bytes ||
        value.size() > std::numeric_limits<std::uint32_t>::max()) {
      throw std::system_error(std::make_error_code(std::errc::message_size),
                              "Dmn_DMesgNet environment transport frame");
    }

    std::lock_guard lock{m_write_mutex};
    const auto fd = m_fd.load(std::memory_order_acquire);
    if (fd < 0) {
      throw std::system_error(std::make_error_code(std::errc::not_connected),
                              "Dmn_DMesgNet environment transport write");
    }

    const auto networkSize = htonl(static_cast<std::uint32_t>(value.size()));
    writeExact(fd, &networkSize, sizeof(networkSize));
    if (!value.empty()) {
      writeExact(fd, value.data(), value.size());
    }
  }

  void write(std::string &&value) override { write(std::as_const(value)); }

  void shutdown() noexcept override {
    const auto fd = m_fd.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) {
      ::shutdown(fd, SHUT_RDWR);
      ::close(fd);
    }
  }

private:
  static void writeExact(int fd, const void *data, std::size_t size) {
    const auto *bytes = static_cast<const char *>(data);
    while (size != 0) {
      int flags{};
#ifdef MSG_NOSIGNAL
      flags = MSG_NOSIGNAL;
#endif
      const auto count = ::send(fd, bytes, size, flags);
      if (count < 0 && errno == EINTR) {
        continue;
      }

      if (count <= 0) {
        throw std::system_error(
            count == 0 ? std::make_error_code(std::errc::connection_reset)
                       : std::error_code(errno, std::system_category()),
            "Dmn_DMesgNet environment transport write");
      }

      bytes += count;
      size -= static_cast<std::size_t>(count);
    }
  }

  bool readExact(void *data, std::size_t size) {
    auto *bytes = static_cast<char *>(data);
    while (size != 0) {
      const auto fd = m_fd.load(std::memory_order_acquire);
      if (fd < 0) {
        return false;
      }

      const auto count = ::recv(fd, bytes, size, 0);
      if (count < 0 && errno == EINTR) {
        continue;
      }

      if (count == 0) {
        return false;
      }

      if (count < 0) {
        throw std::system_error(errno, std::system_category(),
                                "Dmn_DMesgNet environment transport read");
      }

      bytes += count;
      size -= static_cast<std::size_t>(count);
    }

    return true;
  }

  std::atomic<int> m_fd;
  std::size_t m_max_frame_bytes;
  std::mutex m_write_mutex;
};

int connectEndpoint(const Dmn_DMesgNetDiscovery::Endpoint &endpoint) {
  sockaddr_storage address{};
  socklen_t addressSize{};
  int family{};

  if (endpoint.address.family == Dmn_DiscoveryAddressFamily::IPv4 &&
      endpoint.address.bytes.size() == sizeof(in_addr)) {
    auto *ipv4 = reinterpret_cast<sockaddr_in *>(&address);
    ipv4->sin_family = AF_INET;
    ipv4->sin_port = htons(endpoint.port);
    std::memcpy(&ipv4->sin_addr, endpoint.address.bytes.data(),
                endpoint.address.bytes.size());
    addressSize = sizeof(*ipv4);
    family = AF_INET;
  } else if (endpoint.address.family == Dmn_DiscoveryAddressFamily::IPv6 &&
             endpoint.address.bytes.size() == sizeof(in6_addr)) {
    auto *ipv6 = reinterpret_cast<sockaddr_in6 *>(&address);
    ipv6->sin6_family = AF_INET6;
    ipv6->sin6_port = htons(endpoint.port);
    std::memcpy(&ipv6->sin6_addr, endpoint.address.bytes.data(),
                endpoint.address.bytes.size());
    ipv6->sin6_scope_id = endpoint.address.interface_index.value_or(0);
    addressSize = sizeof(*ipv6);
    family = AF_INET6;
  } else {
    throw std::invalid_argument(
        "Dmn_DMesgNet environment transport received an invalid address");
  }

  const auto fd = ::socket(family, SOCK_STREAM, 0);
  if (fd < 0) {
    throw std::system_error(errno, std::system_category(),
                            "Dmn_DMesgNet environment transport socket");
  }

  if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), addressSize) <
      0) {
    const auto error = std::error_code(errno, std::system_category());
    ::close(fd);

    throw std::system_error(error,
                            "Dmn_DMesgNet environment transport connect");
  }

  return fd;
}

class EnvironmentTrustedSession final : public Dmn_DMesgNetDiscovery::Session {
public:
  EnvironmentTrustedSession(
      std::string local_node_identity,
      const Dmn_DMesgNetDiscovery::EnvironmentTrusted::Options &options,
      SocketFd &fd)
      : m_io{std::make_shared<TcpIo>(fd.get(), options.max_frame_bytes)} {
    // Transfer ownership only after TcpIo construction succeeds.
    static_cast<void>(fd.release());
#ifdef FIU_ENABLE
    if (fiu_fail("dmn/discovery/dmesgnet/network-allocation")) {
      throw std::bad_alloc{};
    }
#endif
    m_network = std::make_unique<Dmn_DMesgNet>(
        local_node_identity, m_io, m_io,
        Dmn_DMesgNet::Options{options.max_frame_bytes,
                              options.max_pending_messages,
                              options.max_pending_bytes});
  }

  void shutdown() noexcept override {
    if (m_network) {
      m_network.reset();
    }

    m_io->shutdown();
  }

  [[nodiscard]] Dmn_DMesg::HandlerType
  openHandler(std::string_view name, std::string_view topic) override {
    if (!m_network) {
      return {};
    }

    return m_network->openHandler(name, topic);
  }

  [[nodiscard]] bool authenticated() const noexcept override { return false; }

private:
  std::shared_ptr<TcpIo> m_io;
  std::unique_ptr<Dmn_DMesgNet> m_network;
};

} // namespace

struct Dmn_DMesgNetDiscovery::Impl {
  struct Peer {
    std::unique_ptr<Session> m_session;
    Endpoint m_endpoint;
    std::string m_fingerprint;
    std::uint64_t m_generation{};
    bool m_ready_emitted{};
  };

  struct Retry {
    Endpoint m_endpoint;
    std::string m_fingerprint;
    std::uint64_t m_generation{};
    std::size_t m_attempts{};
    Clock::time_point m_due{};
  };

  struct Generation {
    std::uint64_t m_id;
    std::string m_fingerprint;
  };

  Impl(Policy value, TransportFactory make, StatusHandler notify)
      : m_policy{std::move(value)}, m_factory{std::move(make)},
        m_handler{std::move(notify)} {}

  Status setLocked(StatusKind kind, std::string detail = {},
                   std::uint64_t generation = {}) {
    m_last = Status{kind, m_peers.size(), generation, std::move(detail)};

    return m_last;
  }

  void notify(Status status) const {
    if (m_handler) {
      m_handler(status);
    }
  }

  static std::expected<std::map<std::string, std::vector<std::uint8_t>>,
                       std::string>
  metadata(const Dmn_DiscoveryCandidate &candidate, const Policy &policy) {
    if (candidate.txt_state != Dmn_DiscoveryTxtState::Present ||
        candidate.txt.size() > policy.max_txt_entries) {
      return std::unexpected{"TXT metadata is incomplete or oversized"};
    }

    std::size_t bytes{};
    std::map<std::string, std::vector<std::uint8_t>> values;
    for (const auto &raw : candidate.txt) {
      if (raw.size() > policy.max_field_bytes ||
          raw.size() > policy.max_txt_bytes ||
          bytes > policy.max_txt_bytes - raw.size()) {
        return std::unexpected{"TXT metadata exceeds policy limits"};
      }

      bytes += raw.size();

      const auto split = std::find(raw.begin(), raw.end(), '=');
      if (split == raw.end() || split == raw.begin()) {
        return std::unexpected{"malformed TXT metadata"};
      }

      std::string key(raw.begin(), split);
      std::vector<std::uint8_t> value(split + 1, raw.end());
      if (value.empty() || value.size() > policy.max_field_bytes ||
          !values.emplace(std::move(key), std::move(value)).second) {
        return std::unexpected{"duplicate or empty TXT metadata"};
      }
    }

    return values;
  }

  std::expected<Endpoint, std::string>
  validate(const Dmn_DiscoveryCandidate &candidate) const {
    if (!sameDnsName(candidate.key.service_type, m_policy.service_type) ||
        !sameDnsName(candidate.key.domain, m_policy.domain) ||
        (m_policy.interface_index &&
         candidate.key.interface_index != m_policy.interface_index)) {
      return std::unexpected{"candidate does not match discovery policy"};
    }

    if (candidate.key.instance.empty() ||
        candidate.resolution != Dmn_DiscoveryResolutionState::Resolved ||
        candidate.record_state != Dmn_DiscoveryRecordState::Monitoring ||
        !candidate.srv || candidate.srv->port == 0 ||
        candidate.srv->target.empty() || candidate.srv->target == "." ||
        candidate.hostname.empty() || candidate.addresses.empty()) {
      return std::unexpected{"candidate endpoint is incomplete"};
    }

    const auto usable = [](const Dmn_DiscoveryAddress &address) {
      if (address.family == Dmn_DiscoveryAddressFamily::IPv4) {
        return address.bytes.size() == sizeof(in_addr);
      }

      if (address.bytes.size() != sizeof(in6_addr)) {
        return false;
      }

      const bool linkLocal{address.bytes[0] == 0xfe &&
                           (address.bytes[1] & 0xc0) == 0x80};

      return !linkLocal || address.interface_index.has_value();
    };
    if (!std::ranges::any_of(candidate.addresses, usable)) {
      return std::unexpected{"candidate has no usable address"};
    }

    auto values = metadata(candidate, m_policy);
    if (!values) {
      return std::unexpected{values.error()};
    }

    const auto get = [&](std::string_view name) -> std::optional<std::string> {
      const auto iterator = values->find(std::string{name});
      if (iterator == values->end()) {
        return std::nullopt;
      }

      return std::string(iterator->second.begin(), iterator->second.end());
    };

    const auto node = get("node");
    const auto version = get("version");
    const auto transport = get("transport");
    const auto auth = values->find("auth");
    if (!node || !version || !transport || auth == values->end() ||
        *node != m_policy.node_identity ||
        *version != m_policy.protocol_version ||
        *transport != m_policy.transport || auth->second.empty()) {
      return std::unexpected{"candidate metadata is not accepted by policy"};
    }

    const auto address{std::ranges::find_if(
        candidate.addresses, [](const Dmn_DiscoveryAddress &item) {
          return item.family == Dmn_DiscoveryAddressFamily::IPv4 &&
                 item.bytes.size() == sizeof(in_addr);
        })};
    const auto selectedAddress{
        address == candidate.addresses.end()
            ? std::ranges::find_if(candidate.addresses, usable)
            : address};

    return Endpoint{candidate.key,      *node,
                    *version,           *transport,
                    candidate.hostname, candidate.srv->port,
                    *selectedAddress,   auth->second};
  }

  void scheduleRetryLocked(const Key &key, Endpoint endpoint,
                           std::string candidateFingerprint,
                           std::uint64_t generation, std::size_t attempts,
                           Clock::time_point now) {
    if (attempts > m_policy.max_retries) {
      return;
    }

    m_retries.insert_or_assign(
        key,
        Retry{std::move(endpoint), std::move(candidateFingerprint), generation,
              attempts, retryDeadline(now, m_policy.retry_delay)});
  }

  Policy m_policy;
  TransportFactory m_factory;
  StatusHandler m_handler;
  mutable std::mutex m_mutex;
  std::map<Key, Peer, KeyLess> m_peers;
  std::map<Key, Retry, KeyLess> m_retries;
  std::map<Key, Generation, KeyLess> m_generations;
  Status m_last{};
  std::uint64_t m_next_generation{};
  bool m_started{};
};

Dmn_DMesgNetDiscovery::Dmn_DMesgNetDiscovery(Policy policy,
                                             TransportFactory factory,
                                             StatusHandler handler)
    : m_impl{std::make_unique<Impl>(std::move(policy), std::move(factory),
                                    std::move(handler))} {
  if (m_impl->m_policy.service_type.empty() ||
      m_impl->m_policy.node_identity.empty() ||
      m_impl->m_policy.max_peers == 0 ||
      m_impl->m_policy.max_txt_entries == 0 ||
      m_impl->m_policy.max_txt_bytes == 0 ||
      m_impl->m_policy.max_field_bytes == 0 || !m_impl->m_factory) {
    throw std::invalid_argument("invalid DMesgNet discovery policy or factory");
  }
}

Dmn_DMesgNetDiscovery::~Dmn_DMesgNetDiscovery() { shutdown(); }

Dmn_DMesgNetDiscovery::TransportFactory
Dmn_DMesgNetDiscovery::EnvironmentTrusted::factory(
    std::string local_node_identity) {
  return factory(std::move(local_node_identity), Options{});
}

Dmn_DMesgNetDiscovery::TransportFactory
Dmn_DMesgNetDiscovery::EnvironmentTrusted::factory(
    std::string local_node_identity, Options options) {
  if (local_node_identity.empty() || options.max_frame_bytes == 0 ||
      options.max_pending_messages == 0 || options.max_pending_bytes == 0) {
    throw std::invalid_argument(
        "invalid environment-trusted DMesgNet adapter options");
  }

  return [local_node_identity = std::move(local_node_identity),
          options](const Endpoint &endpoint) -> FactoryResult {
    try {
      SocketFd fd{connectEndpoint(endpoint)};
#ifdef FIU_ENABLE
      if (fiu_fail("dmn/discovery/dmesgnet/session-allocation")) {
        throw std::bad_alloc{};
      }
#endif

      return std::make_unique<EnvironmentTrustedSession>(local_node_identity,
                                                         options, fd);
    } catch (const std::exception &error) {
      return std::unexpected(FactoryError{error.what(), true});
    }
  };
}

void Dmn_DMesgNetDiscovery::start() {
  std::optional<Status> notification;
  {
    std::lock_guard lock(m_impl->m_mutex);
    if (!m_impl->m_started) {
      m_impl->m_started = true;
      notification = m_impl->setLocked(StatusKind::Started);
    }
  }

  if (notification) {
    m_impl->notify(*notification);
  }
}

void Dmn_DMesgNetDiscovery::shutdown() noexcept {
  if (!m_impl) {
    return;
  }

  std::optional<Status> notification;
  std::vector<std::unique_ptr<Session>> sessions;
  {
    std::lock_guard lock(m_impl->m_mutex);
    if (!m_impl->m_started) {
      return;
    }

    m_impl->m_started = false;
    m_impl->m_retries.clear();
    m_impl->m_generations.clear();
    for (auto &entry : m_impl->m_peers) {
      sessions.push_back(std::move(entry.second.m_session));
    }

    m_impl->m_peers.clear();
    notification = m_impl->setLocked(StatusKind::Stopped);
  }

  for (auto &session : sessions) {
    session->shutdown();
  }

  if (notification) {
    m_impl->notify(*notification);
  }
}

bool Dmn_DMesgNetDiscovery::running() const noexcept {
  std::lock_guard lock(m_impl->m_mutex);

  return m_impl->m_started;
}

auto Dmn_DMesgNetDiscovery::admitAuthenticated(
    Dmn_DiscoveryAuthenticator &authenticator, Dmn_DiscoveryHandshakeIo &io,
    const Dmn_DiscoveryHandshakeRequest &request,
    std::function<std::unique_ptr<Session>()> make_session) -> FactoryResult {
  const auto authenticated{authenticator.authenticate(io, request)};
  if (!authenticated.m_succeeded) {
    const auto reason{authenticated.m_reason == Dmn_DiscoveryAuthReason::None
                          ? Dmn_DiscoveryAuthReason::Protocol
                          : authenticated.m_reason};

    return std::unexpected(authFactoryError(reason, authenticated.m_transient));
  }

  if (request.m_role == Dmn_DiscoveryHandshakeRole::Connector &&
      !request.m_expected_peer_identity.empty() &&
      authenticated.m_peer_identity != request.m_expected_peer_identity) {
    return std::unexpected(
        authFactoryError(Dmn_DiscoveryAuthReason::Authentication, false));
  }

  if (!make_session) {
    return std::unexpected(
        authFactoryError(Dmn_DiscoveryAuthReason::Resource, false));
  }

  auto session{make_session()};
  if (!session) {
    return std::unexpected(
        authFactoryError(Dmn_DiscoveryAuthReason::Resource, false));
  }

  return session;
}

std::size_t Dmn_DMesgNetDiscovery::peerCount() const noexcept {
  std::lock_guard lock(m_impl->m_mutex);

  return m_impl->m_peers.size();
}

Dmn_DMesgNetDiscovery::Status Dmn_DMesgNetDiscovery::status() const {
  std::lock_guard lock(m_impl->m_mutex);

  return m_impl->m_last;
}

std::expected<Dmn_DMesg::HandlerType, std::string>
Dmn_DMesgNetDiscovery::openHandler(const Dmn_DiscoveryServiceKey &key,
                                   std::string_view name,
                                   std::string_view topic) {
  std::lock_guard lock{m_impl->m_mutex};
  const auto peer{m_impl->m_peers.find(key)};
  if (peer == m_impl->m_peers.end()) {
    return std::unexpected{"peer is not admitted"};
  }

  auto handler{peer->second.m_session->openHandler(name, topic)};
  if (!handler) {
    return std::unexpected{"session does not expose a DMesgNet publisher"};
  }

  return handler;
}

void Dmn_DMesgNetDiscovery::handle(Dmn_DiscoveryEvent event,
                                   std::chrono::steady_clock::time_point now) {
  if (event.kind == Dmn_DiscoveryEventKind::Removed) {
    if (!event.key) {
      return;
    }

    std::optional<Status> notification;
    std::unique_ptr<Session> session;
    {
      std::lock_guard lock(m_impl->m_mutex);
      if (!m_impl->m_started) {
        return;
      }

      const auto generation{m_impl->m_generations.find(*event.key)};
      if (event.candidate && generation != m_impl->m_generations.end() &&
          generation->second.m_fingerprint != fingerprint(*event.candidate)) {
        return;
      }

      m_impl->m_retries.erase(*event.key);
      m_impl->m_generations.erase(*event.key);
      const auto iterator = m_impl->m_peers.find(*event.key);
      if (iterator == m_impl->m_peers.end()) {
        return;
      }

      session = std::move(iterator->second.m_session);
      m_impl->m_peers.erase(iterator);
      notification = m_impl->setLocked(StatusKind::Removed);
    }

    if (session) {
      session->shutdown();
    }

    if (notification) {
      m_impl->notify(*notification);
    }

    return;
  }

  if (event.kind != Dmn_DiscoveryEventKind::Added &&
      event.kind != Dmn_DiscoveryEventKind::Changed) {
    return;
  }

  if (!event.candidate) {
    return;
  }

  const auto candidateFingerprint = fingerprint(*event.candidate);
  std::optional<Status> notification;
  std::unique_ptr<Session> replacedSession;
  Endpoint endpoint;
  Key key;
  std::uint64_t generation{};
  {
    std::lock_guard lock(m_impl->m_mutex);
    if (!m_impl->m_started) {
      return;
    }

    const auto validated = m_impl->validate(*event.candidate);
    if (!validated) {
      const auto iterator = m_impl->m_peers.find(event.candidate->key);
      if (iterator != m_impl->m_peers.end()) {
        replacedSession = std::move(iterator->second.m_session);
        m_impl->m_peers.erase(iterator);
      }

      m_impl->m_retries.erase(event.candidate->key);
      m_impl->m_generations.erase(event.candidate->key);
      notification = m_impl->setLocked(StatusKind::Rejected, validated.error());
    } else {
      endpoint = *validated;
      key = endpoint.key;
      const auto iterator = m_impl->m_peers.find(key);
      if (iterator != m_impl->m_peers.end() &&
          iterator->second.m_fingerprint == candidateFingerprint) {
        notification = m_impl->setLocked(StatusKind::Duplicate);
      } else {
        if (iterator != m_impl->m_peers.end()) {
          replacedSession = std::move(iterator->second.m_session);
          m_impl->m_peers.erase(iterator);
        }

        m_impl->m_retries.erase(key);
        if (m_impl->m_peers.size() >= m_impl->m_policy.max_peers) {
          m_impl->m_generations.erase(key);
          notification =
              m_impl->setLocked(StatusKind::Capacity, "peer capacity reached");
        } else {
          generation = ++m_impl->m_next_generation;
          m_impl->m_generations.insert_or_assign(
              key, Impl::Generation{generation, candidateFingerprint});
        }
      }
    }
  }

  if (replacedSession) {
    replacedSession->shutdown();
  }

  if (notification) {
    m_impl->notify(*notification);
    if (generation == 0) {
      return;
    }
  }

  if (generation == 0) {
    return;
  }

  auto result = m_impl->m_factory(endpoint);
  if (result && !*result) {
    result =
        std::unexpected(FactoryError{"factory returned a null session", false});
  }

  std::unique_ptr<Session> abandonedSession;
  {
    std::lock_guard lock(m_impl->m_mutex);
    const auto currentGeneration = m_impl->m_generations.find(key);
    if (!m_impl->m_started ||
        currentGeneration == m_impl->m_generations.end() ||
        currentGeneration->second.m_id != generation) {
      if (result) {
        abandonedSession = std::move(*result);
      }
    } else if (!result) {
      if (retriableFailure(result.error()) &&
          m_impl->m_policy.max_retries > 0) {
        m_impl->scheduleRetryLocked(key, endpoint, candidateFingerprint,
                                    generation, 1, now);
        notification = m_impl->setLocked(StatusKind::RetryScheduled,
                                         failureDetail(result.error()));
      } else {
        notification = m_impl->setLocked(terminalFailureKind(result.error()),
                                         failureDetail(result.error()));
      }
    } else {
      const auto iterator = m_impl->m_peers.find(key);
      if (iterator != m_impl->m_peers.end()) {
        abandonedSession = std::move(*result);
      } else if (m_impl->m_peers.size() >= m_impl->m_policy.max_peers) {
        abandonedSession = std::move(*result);
        m_impl->m_generations.erase(key);
        notification =
            m_impl->setLocked(StatusKind::Capacity, "peer capacity reached");
      } else {
        const auto readyNow{(*result)->ready()};
        const auto kind = !readyNow ? StatusKind::Admitted
                          : (*result)->authenticated()
                              ? StatusKind::Ready
                              : StatusKind::ConnectedUnverified;
        m_impl->m_peers.emplace(key, Impl::Peer{std::move(*result), endpoint,
                                                candidateFingerprint,
                                                generation, readyNow});
        notification = m_impl->setLocked(kind, {}, generation);
      }
    }
  }

  if (abandonedSession) {
    abandonedSession->shutdown();
  }

  if (notification) {
    m_impl->notify(*notification);
  }
}

void Dmn_DMesgNetDiscovery::sessionLost(
    const Dmn_DiscoveryServiceKey &key, std::uint64_t generation,
    bool transient, std::chrono::steady_clock::time_point now) {
  std::optional<Status> notification;
  std::unique_ptr<Session> session;
  {
    std::lock_guard lock(m_impl->m_mutex);
    const auto currentGeneration = m_impl->m_generations.find(key);
    if (!m_impl->m_started ||
        currentGeneration == m_impl->m_generations.end() ||
        currentGeneration->second.m_id != generation) {
      return;
    }

    const auto iterator = m_impl->m_peers.find(key);
    if (iterator == m_impl->m_peers.end() ||
        iterator->second.m_generation != generation) {
      return;
    }

    auto endpoint = iterator->second.m_endpoint;
    auto candidateFingerprint = iterator->second.m_fingerprint;
    session = std::move(iterator->second.m_session);
    m_impl->m_peers.erase(iterator);
    if (transient && m_impl->m_policy.max_retries > 0) {
      m_impl->scheduleRetryLocked(key, std::move(endpoint),
                                  std::move(candidateFingerprint), generation,
                                  1, now);
      notification = m_impl->setLocked(StatusKind::RetryScheduled);
    } else {
      notification = m_impl->setLocked(StatusKind::SessionLost, {}, generation);
    }
  }

  if (session) {
    session->shutdown();
  }

  if (notification) {
    m_impl->notify(*notification);
  }
}

void Dmn_DMesgNetDiscovery::retry(std::chrono::steady_clock::time_point now) {
  std::vector<std::pair<Key, Impl::Retry>> due;
  std::vector<Status> readyNotes;
  {
    std::lock_guard lock(m_impl->m_mutex);
    if (!m_impl->m_started) {
      return;
    }

    for (auto iterator = m_impl->m_retries.begin();
         iterator != m_impl->m_retries.end();) {
      if (iterator->second.m_due <= now) {
        due.emplace_back(iterator->first, std::move(iterator->second));
        iterator = m_impl->m_retries.erase(iterator);
      } else {
        ++iterator;
      }
    }

    for (auto &[key, peer] : m_impl->m_peers) {
      const auto generation{m_impl->m_generations.find(key)};
      if (generation == m_impl->m_generations.end() ||
          generation->second.m_id != peer.m_generation ||
          peer.m_ready_emitted || peer.m_session == nullptr ||
          !peer.m_session->ready()) {
        continue;
      }

      peer.m_ready_emitted = true;
      readyNotes.push_back(
          m_impl->setLocked(StatusKind::Ready, {}, peer.m_generation));
    }
  }

  for (const auto &note : readyNotes) {
    m_impl->notify(note);
  }

  for (auto &[key, retryState] : due) {
    auto result = m_impl->m_factory(retryState.m_endpoint);
    if (result && !*result) {
      result = std::unexpected(
          FactoryError{"factory returned a null session", false});
    }

    std::optional<Status> notification;
    std::unique_ptr<Session> abandonedSession;
    {
      std::lock_guard lock(m_impl->m_mutex);
      const auto currentGeneration = m_impl->m_generations.find(key);
      if (!m_impl->m_started ||
          currentGeneration == m_impl->m_generations.end() ||
          currentGeneration->second.m_id != retryState.m_generation) {
        if (result) {
          abandonedSession = std::move(*result);
        }
      } else if (!result) {
        if (retriableFailure(result.error()) &&
            retryState.m_attempts < m_impl->m_policy.max_retries) {
          m_impl->scheduleRetryLocked(
              key, retryState.m_endpoint, retryState.m_fingerprint,
              retryState.m_generation, retryState.m_attempts + 1, now);
          notification = m_impl->setLocked(StatusKind::RetryScheduled,
                                           failureDetail(result.error()));
        } else {
          notification =
              m_impl->setLocked(terminalFailureKind(result.error(), true),
                                failureDetail(result.error()));
        }
      } else if (m_impl->m_peers.contains(key)) {
        abandonedSession = std::move(*result);
      } else if (m_impl->m_peers.size() >= m_impl->m_policy.max_peers) {
        abandonedSession = std::move(*result);
        m_impl->m_generations.erase(key);
        notification =
            m_impl->setLocked(StatusKind::Capacity, "peer capacity reached");
      } else {
        const auto readyNow{(*result)->ready()};
        const auto kind = !readyNow ? StatusKind::Admitted
                          : (*result)->authenticated()
                              ? StatusKind::Ready
                              : StatusKind::ConnectedUnverified;
        m_impl->m_peers.emplace(
            key, Impl::Peer{std::move(*result), retryState.m_endpoint,
                            retryState.m_fingerprint, retryState.m_generation,
                            readyNow});
        notification = m_impl->setLocked(kind, {}, retryState.m_generation);
      }
    }

    if (abandonedSession) {
      abandonedSession->shutdown();
    }

    if (notification) {
      m_impl->notify(*notification);
    }
  }
}

} // namespace dmn
