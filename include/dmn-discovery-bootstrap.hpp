/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-discovery-bootstrap.hpp
 * @brief Discover-then-extract bootstrap helpers on top of the DNS-SD client.
 *
 * Overview
 * --------
 * This header defines the MVP bootstrap layer specified in
 * docs/specs/dmn-discover-bootstrap-spec.md. An agent advertises a service
 * whose TXT record carries bootstrap metadata (for example
 * `bootstrap=broker.example:9092`), and a client obtains one validated
 * endpoint through a single bounded helper call instead of composing browse,
 * snapshot polling and TXT decoding itself.
 *
 * The helpers are a thin composition over Dmn_DiscoveryClient. They add no
 * new backend, no new threading model, and no trust decision: TXT data is
 * validated for format only, remains untrusted input, and consumers are
 * responsible for content policy (for example requiring TLS).
 *
 * Key Responsibilities
 * --------------------
 * - Validate and encode DNS-SD TXT entries per RFC 6763 section 6.
 * - Extract a single TXT value from an owned discovery candidate.
 * - Validate a `host:port` bootstrap endpoint string without resolving it.
 * - Wait for the first fully resolved candidate of a service type and
 *   extract one TXT value, within a mandatory caller-supplied deadline.
 *
 * Thread-Safety
 * -------------
 * The pure helpers are reentrant. resolveFirstDiscoveryBootstrap() blocks the
 * calling thread until a match, an error, or the deadline; it never invokes a
 * caller-supplied browser handler. The overload creating an internal client
 * stops its browser and shuts the client down on every exit path.
 *
 * Architecture
 * ------------
 * This header sits above dmn-discovery.hpp and is not part of the native
 * stack. See that header's layer index. It composes the public client only.
 * It does not connect a socket, choose Avahi or Bonjour, or decide trust.
 */

#ifndef DMN_DISCOVERY_BOOTSTRAP_HPP_
#define DMN_DISCOVERY_BOOTSTRAP_HPP_

#include "dmn-discovery.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dmn {

/**
 * @brief Validate one TXT key per the bootstrap convention.
 *
 * A valid key is 1-63 bytes of printable US-ASCII (0x20-0x7E) excluding
 * `=`. Comparison is ASCII case-insensitive; encoding preserves case.
 *
 * @param key Candidate key bytes.
 * @return Success or an InvalidArgument error.
 */
[[nodiscard]] Dmn_DiscoveryResult validateDiscoveryTxtKey(std::string_view key);

/**
 * @brief Encode one validated `key=value` TXT entry.
 *
 * The encoded entry is at most 255 bytes, the DNS-SD single-string limit.
 *
 * @param key Validated per validateDiscoveryTxtKey().
 * @param value Opaque value bytes; may be empty.
 * @return The owned entry or an InvalidArgument error.
 */
[[nodiscard]] Dmn_DiscoveryValueResult<Dmn_DiscoveryTxtEntry>
encodeDiscoveryTxtEntry(std::string_view key, std::string_view value);

/**
 * @brief Validate an ordered TXT entry list for advertisement.
 *
 * Every entry must be a nonempty, at most 255-byte `key=value` string with a
 * valid key, and no key may appear twice (ASCII case-insensitive). An empty
 * list is valid and represents an empty TXT record.
 *
 * @param entries Entries to validate.
 * @return Success or an InvalidArgument error naming the offending entry.
 */
[[nodiscard]] Dmn_DiscoveryResult
validateDiscoveryTxtEntries(const std::vector<Dmn_DiscoveryTxtEntry> &entries);

/**
 * @brief Extract the value of the first TXT entry matching a key.
 *
 * Key comparison is ASCII case-insensitive. If a key appears more than once,
 * the first occurrence wins and later duplicates are ignored, following
 * RFC 6763 section 6.4. An entry without `=` yields an empty value.
 *
 * @param candidate Owned discovery candidate to inspect.
 * @param key Key to look up; must pass validateDiscoveryTxtKey().
 * @return The value, empty when the key is absent or the candidate's TXT is
 *         not Present, or an InvalidArgument error for an invalid key.
 */
[[nodiscard]] Dmn_DiscoveryValueResult<std::optional<std::string>>
extractDiscoveryTxtValue(const Dmn_DiscoveryCandidate &candidate,
                         std::string_view key);

/**
 * @brief Validate a `host:port` bootstrap endpoint without resolving it.
 *
 * The host part is a nonempty DNS name, IPv4 literal, or bracketed IPv6
 * literal without whitespace; the port is decimal 1-65535. This is a format
 * check only: it performs no DNS resolution, no connection, and no trust
 * decision.
 *
 * @param endpoint Endpoint string such as `127.0.0.1:9092` or `[::1]:9092`.
 * @return Success or an InvalidArgument error.
 */
[[nodiscard]] Dmn_DiscoveryResult
validateBootstrapEndpoint(std::string_view endpoint);

/**
 * @brief One bounded first-match bootstrap lookup request.
 */
struct Dmn_DiscoveryBootstrapRequest {
  /**
   * @brief DNS-SD service type to browse, for example `_dmnecho._udp`.
   */
  std::string service_type;

  /**
   * @brief DNS domain to browse; defaults to `local.`.
   */
  std::string domain{"local."};

  /**
   * @brief Required instance label, or empty to accept any instance.
   *
   * Comparison is exact, including case; instance labels are case-preserving
   * display strings, so callers pass the exact advertised label.
   */
  std::string instance;

  /**
   * @brief TXT key to extract from the winning candidate; empty skips
   * extraction and returns an empty value.
   */
  std::string txt_key;

  /**
   * @brief Mandatory overall deadline; must be greater than zero.
   */
  std::chrono::milliseconds timeout{5000};

  /**
   * @brief Interface to browse, or empty to browse all interfaces.
   */
  std::optional<std::uint32_t> interface_index;

  /**
   * @brief Address families to resolve; at least one is required.
   */
  std::vector<Dmn_DiscoveryAddressFamily> address_families{
      Dmn_DiscoveryAddressFamily::IPv4};
};

/**
 * @brief Owned outcome of a successful first-match bootstrap lookup.
 */
struct Dmn_DiscoveryBootstrapResult {
  /**
   * @brief Copy of the winning candidate at match time.
   */
  Dmn_DiscoveryCandidate candidate;

  /**
   * @brief Extracted TXT value, when a key was requested and present.
   */
  std::optional<std::string> value;
};

/**
 * @brief Wait for the first fully resolved candidate and extract its TXT
 * value, using a short-lived internal discovery client.
 *
 * A candidate matches when it has a usable SRV record and, when
 * `txt_key` is nonempty, TXT state Present. The first match follows snapshot
 * order at the moment a fully resolved candidate appears; no preference
 * ranking is applied. The internal browser is stopped and the internal
 * client shut down on success, timeout, and error paths.
 *
 * @param request Lookup parameters; timeout must be positive.
 * @return The owned result, an InvalidArgument error for an invalid request,
 *         a Resolution error when no candidate matches before the deadline,
 *         or the underlying browse/creation error.
 */
[[nodiscard]] Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
resolveFirstDiscoveryBootstrap(const Dmn_DiscoveryBootstrapRequest &request);

/**
 * @brief Wait for the first fully resolved candidate and extract its TXT
 * value, using the caller's discovery client.
 *
 * The browser created for this call is owned by the call and is always
 * stopped before returning. The caller's client and event handlers are
 * otherwise untouched.
 *
 * @param client Caller-owned discovery client; must not be shut down.
 * @param request Lookup parameters; timeout must be positive.
 * @return The owned result or an error, as for the client-creating overload.
 */
[[nodiscard]] Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
resolveFirstDiscoveryBootstrap(Dmn_DiscoveryClient &client,
                               const Dmn_DiscoveryBootstrapRequest &request);

namespace detail {

/**
 * @brief Test seam: poll a snapshot provider until one candidate matches.
 *
 * The public resolveFirstDiscoveryBootstrap() overloads are thin wrappers
 * that call this function with a real browser's snapshot() and
 * std::this_thread::sleep_for. Unit tests inject scripted providers; no
 * discovery client or backend is required.
 *
 * @param request Lookup parameters; validated before the first poll.
 * @param poll Snapshot provider; a poll error aborts the lookup.
 * @param sleep Wait function invoked between polls.
 * @return The owned result or an error, as for the public overloads.
 */
using DiscoveryBootstrapPoll =
    std::function<Dmn_DiscoveryValueResult<Dmn_DiscoverySnapshot>()>;

[[nodiscard]] Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
pollFirstDiscoveryBootstrap(
    const Dmn_DiscoveryBootstrapRequest &request,
    const DiscoveryBootstrapPoll &poll,
    const std::function<void(std::chrono::milliseconds)> &sleep);

} // namespace detail

} // namespace dmn

#endif // DMN_DISCOVERY_BOOTSTRAP_HPP_
