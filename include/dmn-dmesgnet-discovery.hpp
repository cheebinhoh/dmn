/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-dmesgnet-discovery.hpp
 * @brief Explicit, policy-gated discovery admission for DMesgNet sessions.
 *
 * Discovery is never connected to DMesgNet implicitly. The caller starts the
 * coordinator and supplies a session factory; the Phase 9.1
 * EnvironmentTrusted factory constructs an unauthenticated, framed TCP
 * session. Phase 9.2 authentication, when enabled by the caller-supplied
 * factory, proves possession of a pre-shared key and does not encrypt the
 * DMesgNet stream. Discovery TXT data remains an untrusted key identifier.
 * Every factory receives only validated, owned endpoint data.
 *
 * Architecture
 * ------------
 * The integration is intentionally a separate layer from both libraries:
 *
 *   Dmn_DiscoveryClient --> Dmn_DMesgNetDiscovery --> TransportFactory
 *          |                         |                     |
 *          |                         |                     +--> Session
 *          |                         `--> bounded peer/retry state
 *          `--> Avahi or Bonjour
 *                                                  |
 *                                                  v
 *                                           Dmn_DMesgNet
 *                                                  |
 *                                                  v
 *                                      Dmn_Io<std::string>
 *
 * The coordinator validates and admits copied discovery candidates but does
 * not own an mDNS backend, parse application configuration or infer trust
 * from TXT data. The factory owns transport construction and authentication.
 * Phase 9.1 uses the environment-trusted TCP adapter; Phase 9.2 can replace
 * only that factory/session boundary without changing discovery or
 * Dmn_DMesgNet.
 *
 * The discovery stack below Dmn_DiscoveryClient is indexed in
 * dmn-discovery.hpp. This coordinator does not include those private
 * headers.
 */

#ifndef DMN_DMESGNET_DISCOVERY_HPP_
#define DMN_DMESGNET_DISCOVERY_HPP_

#include "dmn-discovery-auth.hpp"
#include "dmn-discovery.hpp"
#include "dmn-dmesgnet.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dmn {

/**
 * @brief Admit discovery candidates to explicitly configured DMesgNet sessions.
 *
 * The caller owns discovery and forwards events to this coordinator. The
 * selected factory establishes the transport and determines its trust model.
 * Status callbacks can overlap, and shutdown() does not wait for concurrent
 * factory calls or callbacks. Callers must quiesce concurrent operations
 * before destroying the coordinator.
 */
class Dmn_DMesgNetDiscovery {
public:
  /**
   * @brief Owned transport session returned by an admission factory.
   */
  class Session {
  public:
    virtual ~Session() = default;

    /**
     * @brief Stop the owned transport and DMesgNet session.
     */
    virtual void shutdown() noexcept = 0;

    /**
     * @brief Open a handler on the owned DMesgNet session.
     *
     * The returned proxy is invalid when the session does not expose a
     * DMesgNet publisher. Implementations must not retain the arguments.
     *
     * @param name Handler name.
     * @param topic Topic to receive and publish.
     * @return A handler proxy, or an invalid proxy if unavailable.
     */
    [[nodiscard]] virtual Dmn_DMesg::HandlerType
    openHandler(std::string_view name, std::string_view topic) {
      static_cast<void>(name);
      static_cast<void>(topic);

      return {};
    }

    /**
     * @brief Report whether the session completed transport setup.
     *
     * The default is ready for compatibility with simple injected sessions.
     * This is DMesgNet readiness, not the handshake result. An authenticated
     * session may already be authenticated while this remains false until
     * election or setup completes.
     *
     * @return True when the DMesgNet session is ready for normal use.
     */
    [[nodiscard]] virtual bool ready() const noexcept { return true; }

    /**
     * @brief Report whether the peer was authenticated by the factory.
     *
     * The default is true for compatibility with simple injected sessions.
     * An unauthenticated implementation must override this to return false,
     * as the environment-trusted adapter does.
     *
     * @return True if the factory authenticated the peer.
     */
    [[nodiscard]] virtual bool authenticated() const noexcept { return true; }
  };

  /**
   * @brief Validated, copied endpoint and metadata passed to a factory.
   */
  struct Endpoint {
    /**
     * @brief Identity of the discovered service.
     */
    Dmn_DiscoveryServiceKey key;

    /**
     * @brief Node identity advertised in TXT metadata.
     */
    std::string node_identity;

    /**
     * @brief Protocol version advertised in TXT metadata.
     */
    std::string protocol_version;

    /**
     * @brief Transport identifier advertised in TXT metadata.
     */
    std::string transport;

    /**
     * @brief Discovered SRV target hostname.
     */
    std::string hostname;

    /**
     * @brief Discovered service port in host byte order.
     */
    std::uint16_t port{};

    /**
     * @brief Selected address and optional scope for the transport.
     */
    Dmn_DiscoveryAddress address;

    /**
     * @brief Untrusted `auth` TXT value passed to the factory for validation.
     */
    std::vector<std::uint8_t> credential;
  };

  /**
   * @brief Admission filters, resource bounds and retry configuration.
   */
  struct Policy {
    /**
     * @brief Required DNS-SD service type.
     */
    std::string service_type;

    /**
     * @brief Required DNS domain.
     */
    std::string domain{"local."};

    /**
     * @brief Required service interface, or empty to accept any interface.
     */
    std::optional<std::uint32_t> interface_index;

    /**
     * @brief Required remote node identity from TXT metadata.
     */
    std::string node_identity;

    /**
     * @brief Required protocol version from TXT metadata.
     */
    std::string protocol_version{"1"};

    /**
     * @brief Required transport identifier from TXT metadata.
     */
    std::string transport{"tls"};

    /**
     * @brief Maximum number of admitted peers.
     */
    std::size_t max_peers{16};

    /**
     * @brief Maximum number of TXT entries accepted for a candidate.
     */
    std::size_t max_txt_entries{32};

    /**
     * @brief Maximum total bytes in accepted TXT entries.
     */
    std::size_t max_txt_bytes{4096};

    /**
     * @brief Maximum bytes in an individual TXT entry or value.
     */
    std::size_t max_field_bytes{256};

    /**
     * @brief Maximum retries for a transient factory or session failure.
     */
    std::size_t max_retries{3};

    /**
     * @brief Delay before each retry becomes eligible.
     */
    std::chrono::milliseconds retry_delay{1000};
  };

  /**
   * @brief Coordinator lifecycle, admission or retry outcome.
   */
  enum class StatusKind {
    Started,
    Stopped,
    Admitted,
    Duplicate,
    Removed,
    Rejected,
    Capacity,
    FactoryFailure,
    RetryScheduled,
    RetryExhausted,
    SessionLost,
    Ready,
    ConnectedUnverified,
    AuthenticationFailed,
  };

  /**
   * @brief Most recent coordinator outcome and associated peer state.
   */
  struct Status {
    /**
     * @brief Outcome represented by this status.
     */
    StatusKind kind{StatusKind::Stopped};

    /**
     * @brief Number of admitted peers at the transition.
     */
    std::size_t peer_count{};

    /**
     * @brief Generation associated with the transition, if applicable.
     */
    std::uint64_t generation{};

    /**
     * @brief Human-readable diagnostic, which may be empty.
     */
    std::string detail;
  };

  /**
   * @brief Sanitized factory failure and its retry classification.
   */
  struct FactoryError {
    /**
     * @brief Sanitized diagnostic text; credentials and secrets are forbidden.
     */
    std::string detail;

    /**
     * @brief Whether the failed factory operation is eligible for retry.
     */
    bool transient{};

    /**
     * @brief Typed failure class. Classification must use this, not detail.
     */
    enum class Reason : std::uint8_t {
      Transport,
      Authentication,
      Admission,
      Protocol,
      Resource,
    };

    /**
     * @brief Failure class. Existing two-field initialization stays Transport.
     */
    Reason reason{Reason::Transport};
  };

  using FactoryResult = std::expected<std::unique_ptr<Session>, FactoryError>;
  /// The factory owns transport construction and, when selected,
  /// authentication. Success must contain a non-null session.
  using TransportFactory = std::function<FactoryResult(const Endpoint &)>;
  /// The handler must not throw or call barrier operations. Concurrent
  /// callers may invoke it concurrently; it must synchronize its own state.
  using StatusHandler = std::function<void(const Status &)>;

  /**
   * @brief Authenticate before constructing a session.
   *
   * Failed authentication returns a sanitized error and does not call
   * `make_session`. A connector with a non-empty expected peer identity
   * rejects a mismatched verified identity before session construction.
   *
   * @param authenticator Handshake implementation. It is not stored.
   * @param io Handshake stream. It is not retained.
   * @param request Role, identities, and bounds.
   * @param make_session Called only after success. Must not throw.
   * @return A session, or a typed factory error with no secret material.
   */
  [[nodiscard]] static auto admitAuthenticated(
      Dmn_DiscoveryAuthenticator &authenticator, Dmn_DiscoveryHandshakeIo &io,
      const Dmn_DiscoveryHandshakeRequest &request,
      std::function<std::unique_ptr<Session>()> make_session) -> FactoryResult;

  /**
   * @brief Environment-trusted TCP adapter for isolated deployments.
   *
   * This adapter provides framing and DMesgNet wiring only. It deliberately
   * performs no cryptographic authentication; callers must use it only when
   * the network boundary is trusted. The future authenticated adapter can
   * reuse the same session and factory boundary.
   */
  class EnvironmentTrusted {
  public:
    /**
     * @brief Bounds for the environment-trusted TCP transport.
     */
    struct Options {
      /**
       * @brief Maximum payload bytes in a single framed message.
       */
      std::size_t max_frame_bytes{1024 * 1024};

      /**
       * @brief Maximum queued outbound messages.
       */
      std::size_t max_pending_messages{1024};

      /**
       * @brief Maximum total bytes in queued outbound messages.
       */
      std::size_t max_pending_bytes{4 * 1024 * 1024};
    };

    /**
     * @brief Create a Phase 9.1 environment-trusted transport factory.
     *
     * @param local_node_identity Identity passed to the local DMesgNet node.
     * @return A factory that opens bounded framed TCP sessions.
     * @throws std::invalid_argument if the identity is empty.
     */
    [[nodiscard]] static TransportFactory
    factory(std::string local_node_identity);

    /**
     * @brief Create a Phase 9.1 factory with explicit resource limits.
     *
     * @param local_node_identity Identity passed to the local DMesgNet node.
     * @param options Frame and pending-message bounds.
     * @return A factory that opens bounded framed TCP sessions.
     * @throws std::invalid_argument if an identity or bound is invalid.
     */
    [[nodiscard]] static TransportFactory
    factory(std::string local_node_identity, Options options);
  };

  /**
   * @brief Construct an explicitly controlled discovery coordinator.
   *
   * @param policy Admission filters and resource/retry limits.
   * @param factory Transport/session construction boundary.
   * @param handler Optional status callback; concurrent calls may overlap.
   * @throws std::invalid_argument if required policy values or the factory
   *         are missing.
   */
  Dmn_DMesgNetDiscovery(Policy policy, TransportFactory factory,
                        StatusHandler handler = {});
  ~Dmn_DMesgNetDiscovery();
  Dmn_DMesgNetDiscovery(const Dmn_DMesgNetDiscovery &) = delete;
  Dmn_DMesgNetDiscovery &operator=(const Dmn_DMesgNetDiscovery &) = delete;
  Dmn_DMesgNetDiscovery(Dmn_DMesgNetDiscovery &&) = delete;
  Dmn_DMesgNetDiscovery &operator=(Dmn_DMesgNetDiscovery &&) = delete;

  /**
   * @brief Begin accepting discovery events; repeated calls are harmless.
   */
  void start();

  /**
   * @brief Stop admission, close owned sessions and clear retry state.
   *
   * This does not drain concurrent factory calls or status callbacks.
   */
  void shutdown() noexcept;

  /**
   * @brief Return whether the coordinator currently accepts events.
   *
   * @return True while the coordinator accepts discovery events.
   */
  [[nodiscard]] bool running() const noexcept;

  /**
   * @brief Return the number of currently admitted peers.
   *
   * @return The current peer count.
   */
  [[nodiscard]] std::size_t peerCount() const noexcept;

  /**
   * @brief Copy the latest coordinator status.
   *
   * @return The most recent status.
   */
  [[nodiscard]] Status status() const;

  /**
   * @brief Open a handler on an admitted peer's DMesgNet session.
   *
   * @param key Service key identifying the admitted peer.
   * @param name Handler name.
   * @param topic Topic to receive and publish.
   * @return A handler proxy, or an error when the peer is not admitted or the
   *         session does not expose a DMesgNet publisher.
   */
  [[nodiscard]] std::expected<Dmn_DMesg::HandlerType, std::string>
  openHandler(const Dmn_DiscoveryServiceKey &key, std::string_view name,
              std::string_view topic);

  /**
   * @brief Process one owned browser event; events before start are ignored.
   *
   * @param event Browser event to process.
   * @param now Caller-supplied time used to schedule retries.
   */
  void handle(Dmn_DiscoveryEvent event,
              std::chrono::steady_clock::time_point now =
                  std::chrono::steady_clock::now());

  /**
   * @brief Notify the coordinator that a session was lost.
   *
   * A transient loss is retried only when retry() is called after its due
   * time. The generation must match the currently admitted session.
   *
   * @param key Service whose session was lost.
   * @param generation Generation of the lost session.
   * @param transient Whether the loss is eligible for retry.
   * @param now Caller-supplied time used to schedule retries.
   */
  void sessionLost(const Dmn_DiscoveryServiceKey &key, std::uint64_t generation,
                   bool transient, std::chrono::steady_clock::time_point now);

  /**
   * @brief Execute retries whose caller-supplied time has arrived.
   *
   * No background thread or wall-clock read is used. This makes retry
   * deterministic for library clients and tests.
   *
   * @param now Caller-supplied time against which retry deadlines are checked.
   */
  void retry(std::chrono::steady_clock::time_point now);

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace dmn

#endif // DMN_DMESGNET_DISCOVERY_HPP_
