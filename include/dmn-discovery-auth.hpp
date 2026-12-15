/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-discovery-auth.hpp
 * @brief Public handshake seam for PSK-authenticated discovery sessions.
 *
 * Overview
 * --------
 * Phase 9.2 proves mutual possession of a caller-supplied pre-shared key
 * before a DMesgNet session is constructed. The handshake does not encrypt
 * the resulting stream, identify members inside a shared key, or make
 * discovery TXT metadata trustworthy. TXT credentials are untrusted key
 * identifiers and are never sent on the wire.
 *
 * Key Responsibilities
 * --------------------
 * - Expose a socket-free handshake I/O seam and authenticator result.
 * - Keep PSK lookup and admission decisions in caller-supplied functions.
 * - Return sanitized failures that contain no key, nonce, or MAC material.
 *
 * Thread-Safety
 * -------------
 * Implementations must document their own synchronization. The coordinator
 * may call a factory, and therefore an authenticator, concurrently with
 * status callbacks.
 *
 * Architecture
 * ------------
 * This is not a DNS-SD layer. It includes no discovery, Avahi, or Bonjour
 * header. Dmn_DMesgNetDiscovery, documented in dmn-dmesgnet-discovery.hpp,
 * calls a caller-supplied authenticator through this seam after admission.
 * The discovery stack itself is indexed in dmn-discovery.hpp.
 */

#ifndef DMN_DISCOVERY_AUTH_HPP_
#define DMN_DISCOVERY_AUTH_HPP_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dmn {

/**
 * @brief Role of the local side of one handshake.
 */
enum class Dmn_DiscoveryHandshakeRole : std::uint8_t {
  Connector,
  Acceptor,
};

/**
 * @brief Sanitized reason for an authentication result.
 *
 * `None` is used only for success. Other values are permanent unless the
 * result also marks the failure transient.
 */
enum class Dmn_DiscoveryAuthReason : std::uint8_t {
  None,
  Transport,
  Authentication,
  Admission,
  Protocol,
  Resource,
};

/**
 * @brief Result of one handshake. Diagnostics must not carry secrets.
 */
struct Dmn_DiscoveryAuthResult {
  /**
   * @brief True only after mutual proof and admission succeed.
   */
  bool m_succeeded{};

  /**
   * @brief True when the caller may retry the same endpoint.
   */
  bool m_transient{};

  /**
   * @brief Failure class, or `None` on success.
   */
  Dmn_DiscoveryAuthReason m_reason{Dmn_DiscoveryAuthReason::None};

  /**
   * @brief Fixed diagnostic. Must not contain keys, nonces, or MACs.
   */
  std::string m_detail;

  /**
   * @brief Verified peer identity from the peer hello, if one was accepted.
   */
  std::string m_peer_identity;
};

/**
 * @brief Bounded framed I/O used only during a handshake.
 *
 * Socket polling, descriptor mode, and the concrete stream stay private to
 * the transport. `readFrame` must honor the deadline, including partial I/O.
 */
class Dmn_DiscoveryHandshakeIo {
public:
  virtual ~Dmn_DiscoveryHandshakeIo() = default;

  /**
   * @brief Read one complete frame or return a sanitized error.
   *
   * @param deadline Absolute time after which the read is a transient timeout.
   * @return Frame payload, without the length prefix.
   */
  virtual auto readFrame(std::chrono::steady_clock::time_point deadline)
      -> std::expected<std::vector<std::uint8_t>, std::string> = 0;

  /**
   * @brief Write one complete frame or return a sanitized error.
   *
   * @param payload Frame body, without the length prefix.
   * @return Empty on success.
   */
  virtual auto writeFrame(std::span<const std::uint8_t> payload)
      -> std::expected<void, std::string> = 0;
};

/**
 * @brief Connector key lookup. The argument is an untrusted key identifier.
 */
using Dmn_DiscoveryPskProvider =
    std::function<std::optional<std::vector<std::uint8_t>>(
        std::span<const std::uint8_t> key_id)>;

/**
 * @brief Acceptor key lookup after the connector identity is known.
 */
using Dmn_DiscoveryAcceptorPskProvider =
    std::function<std::optional<std::vector<std::uint8_t>>(
        std::string_view peer_identity)>;

/**
 * @brief Inputs to one authenticator call. PSKs are not stored here.
 */
struct Dmn_DiscoveryHandshakeRequest {
  /**
   * @brief Local handshake role.
   */
  Dmn_DiscoveryHandshakeRole m_role{Dmn_DiscoveryHandshakeRole::Connector};

  /**
   * @brief Local identity advertised in the hello.
   */
  std::string m_local_identity;

  /**
   * @brief Expected peer identity. Empty skips the connector comparison.
   */
  std::string m_expected_peer_identity;

  /**
   * @brief Untrusted discovered credential, used only as a local key id.
   */
  std::vector<std::uint8_t> m_key_id;

  /**
   * @brief One deadline covering the whole handshake.
   */
  std::chrono::milliseconds m_deadline{std::chrono::seconds{5}};

  /**
   * @brief Maximum accepted handshake frame body.
   */
  std::size_t m_max_frame_bytes{1024};
};

/**
 * @brief Performs a handshake over the supplied I/O seam.
 *
 * A reference implementation may be supplied by an opt-in build. Tests and
 * callers can inject a fake. The authenticator must not log or return key
 * material, nonces, or MACs.
 */
class Dmn_DiscoveryAuthenticator {
public:
  virtual ~Dmn_DiscoveryAuthenticator() = default;

  /**
   * @brief Run the handshake and return a sanitized result.
   *
   * @param io Framed handshake transport.
   * @param request Role, identities, and bounds. It does not contain a PSK.
   * @return Success, or a typed failure. Success does not construct a session.
   */
  virtual auto authenticate(Dmn_DiscoveryHandshakeIo &io,
                            const Dmn_DiscoveryHandshakeRequest &request)
      -> Dmn_DiscoveryAuthResult = 0;
};

} // namespace dmn

#endif // DMN_DISCOVERY_AUTH_HPP_
