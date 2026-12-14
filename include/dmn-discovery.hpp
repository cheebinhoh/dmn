/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-discovery.hpp
 * @brief Platform-neutral DNS-SD discovery API declarations and owned values.
 *
 * API Boundary
 * ------------
 * This header defines the portable application-facing contract for explicit
 * service browsing and registration. It exposes no Avahi, Bonjour, D-Bus or
 * other native types. The optional Linux implementation uses Avahi; the
 * macOS implementation uses Bonjour.
 *
 * Ownership and Threading
 * -----------------------
 * Values crossing the API boundary own their strings and byte sequences.
 * Client, browser and registration operations are intended to be
 * thread-safe. A client owns its state worker and serialized callback worker;
 * native callbacks do not run application handlers. Handlers must not throw,
 * block indefinitely, destroy a handle/client, or call barrier operations
 * such as clearCache(), stop() or shutdown(). A callback may run before the
 * call that accepted it returns. See the discovery specification for complete
 * lifecycle and drain-barrier semantics.
 *
 * Discovery is a local observation, not an inventory, reachability check or
 * trusted identity. TXT data is opaque untrusted data.
 *
 * Architecture
 * ------------
 * The public API is the portable boundary for the discovery library:
 *
 *   Dmn_DiscoveryClient
 *          |
 *          v
 *   private session/state worker --> private callback dispatcher
 *          |
 *          +--> shared, backend-neutral record reconciliation
 *          |      and bounded, ordered delivery
 *          |
 *          `--> exactly one platform composition root
 *                  +--> Avahi poller and native objects on Linux
 *                  `--> Bonjour/DNS-SD poller and native objects on macOS
 *
 * The record model and delivery queue are shared orchestration, not a native
 * backend layered above or below the other backend. The selected composition
 * root owns the platform poller, daemon references and native handles; it
 * translates native callbacks into owned backend-neutral contributions, and
 * the shared session worker reconciles them before the dispatcher emits
 * bounded, ordered application events. Linux therefore uses Avahi *or*
 * macOS uses Bonjour/DNS-SD; both are alternate providers of the same seam,
 * never simultaneously active and never dependent on one another.
 * Adding another platform backend should therefore require a new composition
 * root and native adapter, not changes to the public value types, record
 * model, delivery protocol or Dmn_DMesgNet integration.
 *
 * Native backends do not know about Dmn_DMesgNet. The optional
 * Dmn_DMesgNetDiscovery coordinator is a separate integration layer: an
 * application forwards selected discovery events to it, and its injected
 * transport factory decides whether a peer is merely environment-trusted or
 * cryptographically authenticated.
 *
 * Layer index
 * -----------
 * Private headers below are not installed. Read this file for the portable
 * contract, then follow one layer at a time. Each private header names the
 * file above it and the file below it.
 *
 *   application
 *      |
 *      +--> dmn-discovery-bootstrap.hpp   TXT and host:port helper; no connect
 *      +--> dmn-dmesgnet-discovery.hpp    admission only; factory owns transport
 *      |         |
 *      |         `--> dmn-discovery-auth.hpp   handshake seam; no DNS-SD types
 *      |
 *   dmn-discovery.hpp                     this public boundary
 *      |
 *   dmn-discovery-public-conversion.hpp   copies public values to core values
 *   dmn-discovery-session.hpp             state worker and callback dispatch
 *      |
 *      +--> dmn-discovery-command.hpp     bounded commands and poller seam
 *      +--> dmn-discovery-dispatcher.hpp  one callback thread, drain barriers
 *      |         |
 *      |         `--> dmn-discovery-delivery.hpp   ordered queues
 *      +--> dmn-discovery-records.hpp     observed SRV/TXT/address model
 *      +--> dmn-discovery-registration.hpp advertisement state, no native I/O
 *      +--> dmn-discovery-retry.hpp       caller-driven schedule, no threads
 *      +--> dmn-discovery-slots.hpp       lease count; does not free handles
 *      |
 *   dmn-discovery-core.hpp                keys, errors, options, validation
 *      |
 *   exactly one composition root, selected in src/dmn-discovery.cpp:
 *      dmn-discovery-avahi-registration-session.hpp
 *         dmn-discovery-avahi.hpp            poll and client owner
 *         dmn-discovery-avahi-browser.hpp
 *         dmn-discovery-avahi-contribution.hpp
 *            dmn-discovery-avahi-resolver.hpp
 *            dmn-discovery-avahi-record-watch.hpp
 *         dmn-discovery-avahi-registration.hpp
 *         dmn-discovery-avahi-mapping.hpp and dmn-discovery-avahi-error.hpp
 *      dmn-discovery-bonjour-sessions.hpp
 *         dmn-discovery-bonjour-poll.hpp     DNSServiceRef poll and lifetime
 *         dmn-discovery-bonjour-operation.hpp
 *         dmn-discovery-bonjour-browser.hpp
 *         dmn-discovery-bonjour-contribution.hpp
 *            dmn-discovery-bonjour-record.hpp
 *            dmn-discovery-bonjour-address.hpp
 *         dmn-discovery-bonjour-registration.hpp
 *         dmn-discovery-bonjour-mapping.hpp
 *
 * A platform adapter must not include the other platform's headers. Neither
 * adapter includes Dmn_DMesgNet. Adding a backend means a new composition
 * root and native adapters, not a change to this public header.
 */

#ifndef DMN_DISCOVERY_HPP_
#define DMN_DISCOVERY_HPP_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dmn {

/**
 * @brief Stable Dmn category for a discovery operation failure.
 *
 * Callers should branch on this category rather than parse human-readable
 * detail strings. Backend-specific codes, when available, are carried
 * separately by Dmn_DiscoveryError.
 */
enum class Dmn_DiscoveryErrorKind {
  BackendUnavailable,
  CallbackFailure,
  Cancelled,
  Collision,
  Internal,
  InvalidArgument,
  Permission,
  ReentrantCall,
  Resolution,
  ResourceLimit,
  Stopped,
  Unsupported
};

/**
 * @brief Owned discovery failure with an optional native error identity.
 */
struct Dmn_DiscoveryError {
  /**
   * @brief Portable category for programmatic error handling.
   */
  Dmn_DiscoveryErrorKind kind{Dmn_DiscoveryErrorKind::Internal};

  /**
   * @brief Human-readable diagnostic; it may be empty.
   */
  std::string detail;

  /**
   * @brief Native error domain, when provided by the backend.
   */
  std::optional<std::string> backend_domain;

  /**
   * @brief Native error code in the backend domain, when available.
   */
  std::optional<std::int64_t> backend_code;
};

/**
 * @brief Result of an operation that has no success value.
 */
using Dmn_DiscoveryResult = std::expected<void, Dmn_DiscoveryError>;

/**
 * @brief Result of an operation that returns an owned value.
 *
 * @tparam T Type of the success value.
 */
template <typename T>
using Dmn_DiscoveryValueResult = std::expected<T, Dmn_DiscoveryError>;

/**
 * @brief Address family requested or observed by a discovery operation.
 */
enum class Dmn_DiscoveryAddressFamily { IPv4, IPv6 };

/**
 * @brief One owned IP address and its optional IPv6 scope interface.
 *
 * `bytes` contains exactly four bytes for IPv4 or sixteen for IPv6.
 * `interface_index` is the scope for a scoped address when known; an
 * IPv6 link-local address without a known scope is not a usable endpoint.
 */
struct Dmn_DiscoveryAddress {
  /**
   * @brief Address family determining the interpretation of `bytes`.
   */
  Dmn_DiscoveryAddressFamily family{Dmn_DiscoveryAddressFamily::IPv4};

  /**
   * @brief Address bytes in network byte order.
   */
  std::vector<std::uint8_t> bytes;

  /**
   * @brief Observed interface or IPv6 scope index, when known.
   */
  std::optional<std::uint32_t> interface_index;
};

/**
 * @brief Portable identity of one DNS-SD instance.
 *
 * The display spelling is retained. Instance labels are not split on literal
 * dots. A missing interface index represents an interface-unknown result,
 * distinct from every known interface. Identity comparison is DNS-aware and
 * ASCII case-insensitive; ordinary Unicode normalization is not implied.
 */
struct Dmn_DiscoveryServiceKey {
  /**
   * @brief Instance label, such as `Office Printer`.
   *
   * Use nonempty UTF-8 of at most 63 bytes without ASCII control characters.
   * A literal dot is part of the label, not a separator.
   */
  std::string instance;

  /**
   * @brief DNS-SD service type, such as `_ipp._tcp` or `_http._udp`.
   *
   * The name after the first underscore has 1-15 ASCII letters, digits or
   * hyphens, includes a letter, and has no leading, trailing or adjacent
   * hyphens.
   */
  std::string service_type;

  /**
   * @brief DNS domain containing the service, such as `local.`.
   *
   * Current native registration supports only the `local.` domain.
   */
  std::string domain;

  /**
   * @brief Operating-system interface index, when one is known or selected.
   *
   * An observed key without an index has an unknown interface. For an
   * advertisement, an empty value requests all available interfaces. A
   * supplied index must be nonzero and supported by the native backend.
   */
  std::optional<std::uint32_t> interface_index;
};

/**
 * @brief One SRV record observed for a service.
 *
 * `port` is in host byte order. The target is retained as an owned display
 * name; a target of "." or port zero does not describe a usable endpoint.
 */
struct Dmn_DiscoverySrvRecord {
  /**
   * @brief SRV priority advertised by the service.
   */
  std::uint16_t priority{};

  /**
   * @brief SRV weight advertised by the service.
   */
  std::uint16_t weight{};

  /**
   * @brief Service port in host byte order.
   */
  std::uint16_t port{};

  /**
   * @brief DNS name of the service host.
   */
  std::string target;
};

/**
 * @brief Presence information for independently monitored TXT data.
 */
enum class Dmn_DiscoveryTxtState { Unknown, Absent, Present };

/**
 * @brief One opaque, length-delimited TXT entry.
 *
 * The bytes are not NUL-terminated text and must not be interpreted as
 * trusted configuration or credentials.
 */
using Dmn_DiscoveryTxtEntry = std::vector<std::uint8_t>;

/**
 * @brief Current status of SRV/TXT record monitoring for one service.
 */
enum class Dmn_DiscoveryRecordState {
  Unresolved,
  Monitoring,
  MonitoringIncomplete,
  MultipleRecordsUnsupported,
  RecordConflict = MultipleRecordsUnsupported,
  Unavailable
};

/**
 * @brief State of the most recently requested address-resolution attempt.
 */
enum class Dmn_DiscoveryRefreshState { Pending, Succeeded, Failed };

/**
 * @brief Browser-local refresh identifier and its current status.
 */
struct Dmn_DiscoveryRefreshStatus {
  /**
   * @brief Identifier returned when the browser accepted the refresh.
   */
  std::uint64_t id{};

  /**
   * @brief Current outcome of that refresh attempt.
   */
  Dmn_DiscoveryRefreshState state{Dmn_DiscoveryRefreshState::Pending};
};

/**
 * @brief Independently monitored operation that reported a failure.
 */
enum class Dmn_DiscoveryOperation {
  IPv4Address,
  IPv6Address,
  ServiceRecord,
  TextRecord
};

/**
 * @brief Failure retained for one record watch or address lookup.
 */
struct Dmn_DiscoveryFailure {
  /**
   * @brief Record watch or address family that failed.
   */
  Dmn_DiscoveryOperation operation{Dmn_DiscoveryOperation::ServiceRecord};

  /**
   * @brief Typed failure and optional native diagnostic.
   */
  Dmn_DiscoveryError error;

  /**
   * @brief Whether the failed operation is eligible for background retry.
   */
  bool recoverable{};
};

/**
 * @brief Optional observation provenance supplied by a native backend.
 *
 * An unset member means unknown, not false. For multiple active sources,
 * a member is true if any source says true, false if all say false, and
 * unknown otherwise. Provenance is observation metadata, not authentication.
 */
struct Dmn_DiscoveryProvenance {
  /**
   * @brief Whether the backend reports a cached observation.
   */
  std::optional<bool> cached;

  /**
   * @brief Whether the backend reports the service as local.
   */
  std::optional<bool> local;

  /**
   * @brief Whether the observation came from wide-area DNS-SD.
   */
  std::optional<bool> wide_area;

  /**
   * @brief Whether the observation came from multicast discovery.
   */
  std::optional<bool> multicast;
};

/**
 * @brief Resolution state of an observed DNS-SD instance.
 *
 * Partial means a usable SRV record is monitored but no address is currently
 * usable and at least one address lookup has failed. Resolved means at least
 * one usable address is available, even if another lookup has failed.
 */
enum class Dmn_DiscoveryResolutionState {
  Unresolved,
  Resolving,
  Partial,
  Resolved,
  Unavailable
};

/**
 * @brief Owned observation of one interface-scoped service instance.
 *
 * Candidate values are local observations. An absent address is not proof
 * that a service or host is down. `addresses` contains only currently
 * observed, valid results; no address is fabricated for an unresolved
 * service.
 */
struct Dmn_DiscoveryCandidate {
  /**
   * @brief Interface-scoped identity of this service instance.
   */
  Dmn_DiscoveryServiceKey key;

  /**
   * @brief Current address-resolution state.
   */
  Dmn_DiscoveryResolutionState resolution{
      Dmn_DiscoveryResolutionState::Unresolved};

  /**
   * @brief Current SRV and TXT monitoring state.
   */
  Dmn_DiscoveryRecordState record_state{Dmn_DiscoveryRecordState::Unresolved};

  /**
   * @brief Observed singleton SRV record, when available.
   */
  std::optional<Dmn_DiscoverySrvRecord> srv;

  /**
   * @brief SRV target hostname, or empty when no SRV record is available.
   */
  std::string hostname;

  /**
   * @brief Currently usable, observed address candidates.
   */
  std::vector<Dmn_DiscoveryAddress> addresses;

  /**
   * @brief Whether the TXT record is known and present.
   */
  Dmn_DiscoveryTxtState txt_state{Dmn_DiscoveryTxtState::Unknown};

  /**
   * @brief Opaque entries from the observed TXT record, when present.
   */
  std::vector<Dmn_DiscoveryTxtEntry> txt;

  /**
   * @brief Most recent explicit refresh status, if one was requested.
   */
  std::optional<Dmn_DiscoveryRefreshStatus> refresh;

  /**
   * @brief Current per-operation failures retained for this candidate.
   */
  std::vector<Dmn_DiscoveryFailure> failures;

  /**
   * @brief Backend-supplied metadata about the observation's origin.
   */
  Dmn_DiscoveryProvenance provenance;
};

/**
 * @brief Persistent state of a browser's local view and delivery path.
 */
enum class Dmn_DiscoveryBrowserState {
  Running,
  BackendUnavailable,
  Overflow,
  CallbackFailure,
  Failed,
  Stopped
};

/**
 * @brief An owned point-in-time local browser view.
 *
 * `sequence` is the last event sequence assigned when this snapshot was
 * taken; taking a snapshot does not increment it. The snapshot is not a
 * network-wide inventory.
 */
struct Dmn_DiscoverySnapshot {
  /**
   * @brief Browser lifecycle and delivery state at snapshot time.
   */
  Dmn_DiscoveryBrowserState state{Dmn_DiscoveryBrowserState::Running};

  /**
   * @brief Generation of the browser's current local view.
   */
  std::uint64_t epoch{};

  /**
   * @brief Last event sequence assigned when the snapshot was taken.
   */
  std::uint64_t sequence{};

  /**
   * @brief Candidates in the browser's current local view.
   */
  std::vector<Dmn_DiscoveryCandidate> candidates;

  /**
   * @brief Retained browser failure, if any.
   */
  std::optional<Dmn_DiscoveryError> error;
};

/**
 * @brief Data or lifecycle transition delivered to a browser handler.
 */
enum class Dmn_DiscoveryEventKind {
  Added,
  Changed,
  Removed,
  Reset,
  BackendAvailable,
  BackendUnavailable,
  Error
};

/**
 * @brief One ordered, owned browser event.
 *
 * `candidate` is populated for service deltas; `key` may identify an
 * operation-specific error. Control events need not carry either. Event
 * sequence numbers are browser-local and monotonic within the browser
 * lifetime; consumers should resnapshot after Reset or a detected gap.
 */
struct Dmn_DiscoveryEvent {
  /**
   * @brief Type of data or lifecycle transition.
   */
  Dmn_DiscoveryEventKind kind{Dmn_DiscoveryEventKind::Error};

  /**
   * @brief Browser view generation associated with this event.
   */
  std::uint64_t epoch{};

  /**
   * @brief Browser-local event sequence number.
   */
  std::uint64_t sequence{};

  /**
   * @brief Service identity for a data event, when applicable.
   */
  std::optional<Dmn_DiscoveryServiceKey> key;

  /**
   * @brief Owned candidate associated with a service delta.
   */
  std::optional<Dmn_DiscoveryCandidate> candidate;

  /**
   * @brief Error associated with the event, when present.
   */
  std::optional<Dmn_DiscoveryError> error;

  /**
   * @brief Event-associated browser state; use snapshot() for current state.
   */
  Dmn_DiscoveryBrowserState browser_state{Dmn_DiscoveryBrowserState::Running};
};

/**
 * @brief Callback receiving an owned browser event by value.
 */
using Dmn_DiscoveryEventHandler = std::function<void(Dmn_DiscoveryEvent)>;

/**
 * @brief Explicit query for one DNS-SD service type.
 *
 * An empty interface selection requests all available interfaces. The
 * default domain is the explicit mDNS domain `local.`; other domains require
 * an explicit caller choice. Browsing is never started implicitly.
 */
struct Dmn_DiscoveryQuery {
  /**
   * @brief DNS-SD type to browse, in the same format as a service key.
   */
  std::string service_type;

  /**
   * @brief DNS domain to browse; defaults to `local.`.
   */
  std::string domain{"local."};

  /**
   * @brief Selected interface index, or empty to browse all interfaces.
   */
  std::optional<std::uint32_t> interface_index;

  /**
   * @brief Address families to resolve; at least one is required.
   *
   * Each family may appear at most once.
   */
  std::vector<Dmn_DiscoveryAddressFamily> address_families{
      Dmn_DiscoveryAddressFamily::IPv4, Dmn_DiscoveryAddressFamily::IPv6};
};

/**
 * @brief Caller-owned description of an explicitly advertised service.
 *
 * The backend chooses the host target. Advertising does not open a socket,
 * and a successful local acceptance does not mean that registration has
 * completed or that another host has discovered the service.
 */
struct Dmn_DiscoveryAdvertisement {
  /**
   * @brief Requested instance, service type, domain and interface selection.
   */
  Dmn_DiscoveryServiceKey key;

  /**
   * @brief Nonzero service port in host byte order.
   */
  std::uint16_t port{};

  /**
   * @brief Ordered, opaque TXT entries to publish.
   *
   * Avahi rejects multiple entries if any entry is empty; an empty list or a
   * single empty entry represents an empty TXT record.
   */
  std::vector<Dmn_DiscoveryTxtEntry> txt;
};

/**
 * @brief Current locally observed state of one requested registration.
 */
enum class Dmn_DiscoveryRegistrationState {
  Registering,
  Established,
  Collision,
  Unavailable,
  Failed,
  Overflow,
  CallbackFailure,
  Stopped
};

/**
 * @brief Owned registration state, including its last reported failure.
 */
struct Dmn_DiscoveryRegistrationStatus {
  /**
   * @brief Current local registration lifecycle state.
   */
  Dmn_DiscoveryRegistrationState state{
      Dmn_DiscoveryRegistrationState::Registering};

  /**
   * @brief Last retained registration error, if any.
   */
  std::optional<Dmn_DiscoveryError> error;
};

/**
 * @brief Callback receiving an owned registration transition by value.
 */
using Dmn_DiscoveryRegistrationHandler =
    std::function<void(Dmn_DiscoveryRegistrationStatus)>;

/**
 * @brief Finite resource limits and refresh-attempt deadline for a client.
 *
 * These bound Dmn-owned resources and do not reserve daemon, operating
 * system, or network resources. Every count and the deadline must be
 * positive. Native-library and operating-system allocations are outside
 * these limits.
 */
struct Dmn_DiscoveryOptions {
  /**
   * @brief Maximum active browser sessions per client.
   */
  std::size_t max_browsers{16};

  /**
   * @brief Maximum active registration sessions per client.
   */
  std::size_t max_registrations{16};

  /**
   * @brief Maximum distinct service instances in each browser.
   */
  std::size_t max_instances_per_browser{64};

  /**
   * @brief Maximum native-operation slots available to each browser.
   *
   * The Bonjour backend also applies this as a client-wide reference limit.
   */
  std::size_t max_native_operations_per_browser{640};

  /**
   * @brief Maximum distinct observed addresses for each instance.
   */
  std::size_t max_addresses_per_instance{32};

  /**
   * @brief Maximum aggregate TXT entries for each instance.
   */
  std::size_t max_txt_entries_per_instance{64};

  /**
   * @brief Maximum aggregate TXT wire bytes for each instance.
   */
  std::size_t max_txt_bytes_per_instance{4096};

  /**
   * @brief Maximum distinct SRV or TXT records per kind for each instance.
   */
  std::size_t max_records_per_kind_per_instance{8};

  /**
   * @brief Maximum queued data events for each browser.
   */
  std::size_t max_data_events_per_browser{1024};

  /**
   * @brief Maximum queued registration events for each registration.
   */
  std::size_t max_registration_events{32};

  /**
   * @brief Maximum queued lifecycle control events for each session.
   */
  std::size_t max_control_events_per_browser{8};

  /**
   * @brief Maximum ordinary commands queued on the client state worker.
   */
  std::size_t max_queued_commands{256};

  /**
   * @brief Deadline for an explicit address refresh attempt.
   */
  std::chrono::milliseconds refresh_timeout{std::chrono::seconds{5}};
};

class Dmn_DiscoveryClient;

/**
 * @brief Explicit browse session with an owned snapshot and event stream.
 *
 * The browser owns its local view only. clearCache() resets this browser's
 * view and work; it does not flush a system daemon cache or affect another
 * browser. stop() is an idempotent callback-drain barrier. Snapshot state
 * remains inspectable after stop or client shutdown.
 */
class Dmn_DiscoveryBrowser {
public:
  /**
   * @brief Attempt to stop an initialized browser and release its handle.
   */
  ~Dmn_DiscoveryBrowser();
  Dmn_DiscoveryBrowser(const Dmn_DiscoveryBrowser &) = delete;
  Dmn_DiscoveryBrowser &operator=(const Dmn_DiscoveryBrowser &) = delete;
  Dmn_DiscoveryBrowser(Dmn_DiscoveryBrowser &&) = delete;
  Dmn_DiscoveryBrowser &operator=(Dmn_DiscoveryBrowser &&) = delete;

  /**
   * @brief Copy the current owned browser view and lifecycle status.
   *
   * @return The snapshot or an error.
   */
  [[nodiscard]] Dmn_DiscoveryValueResult<Dmn_DiscoverySnapshot>
  snapshot() const;

  /**
   * @brief Request a new bounded resolution attempt for a present key.
   *
   * The returned identifier means the request was accepted locally, not that
   * an address or successful network query is guaranteed.
   *
   * @param key Service to refresh.
   * @return The accepted attempt identifier or an error.
   */
  [[nodiscard]] Dmn_DiscoveryValueResult<std::uint64_t>
  refresh(const Dmn_DiscoveryServiceKey &key);

  /**
   * @brief Reset only this browser's local view and resubmit its query.
   *
   * Returns after local invalidation and restart submission, not after
   * network responses or callback delivery. Not permitted from this
   * browser's callback context.
   *
   * @return Success or an error.
   */
  [[nodiscard]] Dmn_DiscoveryResult clearCache();

  /**
   * @brief Stop this browser, invalidate work and drain started callbacks.
   *
   * Repeated calls are safe. Not permitted from this browser's callback
   * context.
   *
   * @return Success or an error.
   */
  [[nodiscard]] Dmn_DiscoveryResult stop();

private:
  struct Impl;
  explicit Dmn_DiscoveryBrowser(std::shared_ptr<Impl> impl);

  std::shared_ptr<Impl> m_impl;

  friend class Dmn_DiscoveryClient;
};

/**
 * @brief Explicitly requested service registration.
 *
 * stop() withdraws only this registration and drains any callback already
 * started. It does not emit a stopped callback. Status remains inspectable
 * after stop or client shutdown.
 */
class Dmn_DiscoveryRegistration {
public:
  /**
   * @brief Attempt to stop an initialized registration and release its handle.
   */
  ~Dmn_DiscoveryRegistration();

  Dmn_DiscoveryRegistration(const Dmn_DiscoveryRegistration &) = delete;
  Dmn_DiscoveryRegistration &
  operator=(const Dmn_DiscoveryRegistration &) = delete;
  Dmn_DiscoveryRegistration(Dmn_DiscoveryRegistration &&) = delete;
  Dmn_DiscoveryRegistration &operator=(Dmn_DiscoveryRegistration &&) = delete;

  /**
   * @brief Copy the current owned registration state and last error.
   *
   * @return The registration status or an error.
   */
  [[nodiscard]]
  Dmn_DiscoveryValueResult<Dmn_DiscoveryRegistrationStatus> status() const;

  /**
   * @brief Withdraw this registration and drain started callbacks.
   *
   * @return Success or an error.
   */
  [[nodiscard]] Dmn_DiscoveryResult stop();

private:
  struct Impl;
  explicit Dmn_DiscoveryRegistration(std::shared_ptr<Impl> impl);

  std::shared_ptr<Impl> m_impl;

  friend class Dmn_DiscoveryClient;
};

/**
 * @brief Owner of explicitly created browsers, registrations and workers.
 *
 * Client construction configures local resources only; daemon absence alone
 * need not make construction fail. Backend availability and operation
 * outcomes are reported through typed errors and events.
 */
class Dmn_DiscoveryClient {
public:
  /**
   * @brief Create a client with finite, validated resource limits.
   *
   * No browse or registration is started by this factory.
   *
   * @param options Resource limits and refresh deadline.
   * @return The client or an error.
   */
  [[nodiscard]] static Dmn_DiscoveryValueResult<
      std::unique_ptr<Dmn_DiscoveryClient>>
  create(Dmn_DiscoveryOptions options = {});

  /**
   * @brief Attempt to shut down the client and release its workers.
   */
  ~Dmn_DiscoveryClient();

  Dmn_DiscoveryClient(const Dmn_DiscoveryClient &) = delete;
  Dmn_DiscoveryClient &operator=(const Dmn_DiscoveryClient &) = delete;
  Dmn_DiscoveryClient(Dmn_DiscoveryClient &&) = delete;
  Dmn_DiscoveryClient &operator=(Dmn_DiscoveryClient &&) = delete;

  /**
   * @brief Accept an explicit browse query and owned event handler.
   *
   * Acceptance is local submission, not a promise of backend availability
   * or discovered services. The handler may be called before this function
   * returns and is serialized with this client's other callbacks.
   *
   * @param query Service query to submit.
   * @param handler Callback receiving owned events.
   * @return The browser or an error.
   */
  [[nodiscard]] Dmn_DiscoveryValueResult<std::unique_ptr<Dmn_DiscoveryBrowser>>
  browse(Dmn_DiscoveryQuery query, Dmn_DiscoveryEventHandler handler);

  /**
   * @brief Accept an explicit advertisement and owned status handler.
   *
   * Acceptance is not registration completion. A name collision is reported
   * and the instance is not silently renamed.
   *
   * @param advertisement Service to advertise.
   * @param handler Callback receiving registration status.
   * @return The registration or an error.
   */
  [[nodiscard]] Dmn_DiscoveryValueResult<
      std::unique_ptr<Dmn_DiscoveryRegistration>>
  advertise(Dmn_DiscoveryAdvertisement advertisement,
            Dmn_DiscoveryRegistrationHandler handler);

  /**
   * @brief Stop all owned handles and drain/join the client's workers.
   *
   * Repeated calls are safe. Not permitted from this client's callback
   * context.
   *
   * @return Success or an error.
   */
  [[nodiscard]] Dmn_DiscoveryResult shutdown();

private:
  struct Impl;
  explicit Dmn_DiscoveryClient(std::shared_ptr<Impl> impl);

  std::shared_ptr<Impl> m_impl;
};

} // namespace dmn

#endif // DMN_DISCOVERY_HPP_
