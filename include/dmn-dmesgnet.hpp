/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-dmesgnet.hpp
 * @brief Dmn_DMesgNet — network-aware DMesg extension.
 *
 * This header defines Dmn_DMesgNet, an extension of Dmn_DMesg that serializes
 * DMesgPb messages for network I/O and deserializes inbound messages into the
 * local DMesg publish/subscribe flow.
 *
 * Responsibilities:
 * - Serialize and send DMesgPb objects to an output Dmn_Io<std::string>.
 * - Read serialized DMesgPb strings from an input Dmn_Io<std::string> and
 *   publish them locally to Dmn_DMesg subscribers.
 * - Maintain light-weight cluster membership and a cooperative master election
 *   protocol using periodic heartbeats.
 *
 * Design summary (master election and heartbeat):
 * - Each node periodically broadcasts a heartbeat that includes:
 *   - the configured node identifier and initialization/update timestamps,
 *   - the node's current master identifier (if any),
 *   - its known remote-node list (the local node is stored separately).
 *
 * - Node states (high-level):
 *   1. MasterPending: node expects a master's heartbeat; receiving one moves
 *      the node to Ready; timeout may cause self-proclamation as master.
 *   2. Ready: normal operation where a node follows the elected master. If it
 *      receives a relinquish message from the master it may participate in a
 *      re-election.
 *   3. Destroyed: final state announced on shutdown when output is available.
 *
 * - Election/reconciliation rules (summary):
 *   - A node in MasterPending self-elects after the configured number of
 *     heartbeat timer ticks.
 *   - A Ready node may follow a remote master claim from a sender with
 *     greater seniority. Seniority is the ordered pair
 *     (initializedTimestamp, identifier): an earlier timestamp wins, and
 *     equal timestamps are broken by the lexicographically smaller
 *     identifier. Initialization timestamps are best-effort seniority
 *     metadata and are not used for local timeouts.
 *   - A node returns to MasterPending after enough heartbeat ticks without
 *     synchronization from its remote master.
 *
 * Examples (brief):
 * - Nodes A and B exchange system messages. A MasterPending node can
 *   self-elect after its configured timer ticks; a Ready node can later follow
 *   a remote Ready node's master claim if that node has an earlier
 *   initialization timestamp. This is cooperative election, not quorum-based
 *   agreement.
 * - When a new node C joins later, it learns the cluster through received
 *   heartbeats and follows the elected master.
 * - On shutdown, a node stops its input reader without cancelling a transport
 *   whose shutdown unblocks read(), then attempts a final Destroyed heartbeat
 *   if output is available. Nodes receiving it remove the sender from their
 *   known lists.
 *
 * Implementation notes:
 * - Heartbeats are periodic (see DMN_DMESGNET_HEARTBEAT_IN_NS).
 * - Inbound frames stamped with this node's sourcewritehandleridentifier are
 *   echoes of local writes and are ignored. The protocol does not assume the
 *   transport suppresses those echoes. A sys message that claims this node's
 *   name without that stamp is rejected as self-impersonation.
 * - A successful local write means only that the output handler accepted the
 *   payload. It is not evidence that a remote peer received or applied it.
 * - Remote nodes are removed from the known-node list on a Destroyed message.
 *   With liveness enabled, a peer that is not refreshed for the configured
 *   number of delivered heartbeat ticks is suspected and then removed.
 *   Suspicion and removal update only this node's local view. They are not
 *   authority revocation, election input, or proof that the peer failed.
 * - Each node draws one nonzero incarnation at construction and advertises it
 *   in sys messages. Incarnations are unordered identifiers, not ages. A
 *   bounded seen-ledger remembers recent (identifier, incarnation) pairs.
 *   The latest accepted incarnation is retained after removal so a delayed
 *   superseded boot cannot recreate an old record. A Destroyed message
 *   removes the current record; the next heartbeat with the same pair
 *   recreates it without replay. That rejoining view may hold stale topic
 *   state until the next publisher update. A delayed pair older than the
 *   ledger window can still replace a current record; that gap is
 *   best-effort. Peers that omit the field are incarnation zero and are
 *   tracked, but a restart of such a peer is not detectable until Destroyed
 *   or expiry.
 * - Only the current master broadcasts cached topic values when a peer joins
 *   or rejoins. A join observed before mastership stays pending and is covered
 *   by one replay pass when this node becomes master. That pass first publishes
 *   values accepted before Ready, then replays the cache. Replayed messages
 *   carry force and playback. Followers do not replay only because they saw a
 *   join.
 * - Reconciliation maintains a local view of master and membership; peers
 *   can have different views.
 */

#ifndef DMN_DMESGNET_HPP_
#define DMN_DMESGNET_HPP_

#include "dmn-debug.hpp"
#include "dmn-dmesg-pb-util.hpp"
#include "dmn-dmesg.hpp"
#include "dmn-io.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/time.h>
#include <unordered_map>
#include <utility>

namespace dmn {

/**
 * @brief Heartbeat period in nanoseconds (1 second).
 */
#define DMN_DMESGNET_HEARTBEAT_IN_NS (1000000000)

/**
 * @brief Maximum number of consecutive heartbeat cycles to wait for a master
 *         acknowledgement before declaring self as master.
 */
#define DMN_DMESGNET_MASTERPENDING_MAX_COUNTER (3)

/**
 * @brief Maximum number of consecutive heartbeat cycles to wait for a master
 *         synchronisation confirmation before triggering a re-election.
 */
#define DMN_DMESGNET_MASTERSYNC_MAX_COUNTER (5)

/**
 * @brief Best-effort bridge between local DMesg and caller-supplied I/O.
 *
 * Readiness and counters describe only local state and do not establish remote
 * delivery, consensus, or authenticated peer identity.
 */
class Dmn_DMesgNet : public Dmn_DMesg {
public:
  /**
   * @brief Owned heartbeat source used for election ticks.
   *
   * Destruction must stop and join callbacks before returning. The factory
   * must not invoke the callback synchronously and must not retain it outside
   * the returned source, including when the factory fails.
   */
  class Heartbeat {
  public:
    /**
     * @brief Destroy the source after stopping and joining its callbacks.
     */
    virtual ~Heartbeat() = default;
  };

  /**
   * @brief Resource limits and optional heartbeat source.
   *
   * Pending messages are rejected when either bound is reached; they are not
   * coalesced. A failed flush can leave messages pending after readiness.
   * Byte limits count serialized sizes, not heap usage; they do not
   * bound transport allocations, other async queues, or the topic cache.
   * The inbound limit is checked after the transport returns a frame.
   * All limits must be nonzero.
   */
  struct Options {
    std::size_t m_max_frame_bytes{1024 * 1024}; ///< Maximum inbound frame.
    std::size_t m_max_pending_messages{1024}; ///< Maximum queued message count.
    std::size_t m_max_pending_bytes{4 * 1024 * 1024}; ///< Queued wire bytes.
    /// Optional heartbeat source; empty selects the one-second real timer.
    /// The factory must return a non-null source and honor Heartbeat's
    /// contract.
    std::function<std::unique_ptr<Heartbeat>(std::function<void()>)>
        m_heartbeat_factory{};
    /// Default delivered ticks before a silent peer is suspected.
    static constexpr std::size_t kDefaultMembershipExpiryTicks{10};
    /// Default delivered ticks before a silent peer is removed.
    static constexpr std::size_t kDefaultMembershipRemovalTicks{15};
    /// Delivered heartbeat ticks before a silent peer is suspected. Zero
    /// disables liveness tracking. Nonzero expiry must be strictly less than
    /// removal; invalid combinations are clamped to the defaults.
    std::size_t m_membership_expiry_ticks{kDefaultMembershipExpiryTicks};
    /// Delivered heartbeat ticks before a silent peer is removed. Zero
    /// disables liveness tracking. Removal is a local view change only.
    std::size_t m_membership_removal_ticks{kDefaultMembershipRemovalTicks};
  };

  /**
   * @brief Local observations; counters do not imply remote delivery.
   *
   * A successful local write means only that the output handler accepted the
   * payload. It does not mean a remote peer received or applied it.
   * Fields are sampled independently and may reflect concurrent updates.
   */
  struct Status {
    std::uint64_t m_malformed_input{}; ///< Empty or unparseable input.
    std::uint64_t m_invalid_input{};   ///< Parseable invalid envelopes.
    std::uint64_t m_oversized_input{}; ///< Oversized frames or datagrams.
    std::uint64_t m_input_failures{}; ///< Input errors that stopped the reader.
    std::uint64_t m_pending_overflow{}; ///< Messages rejected by queue limits.
    std::uint64_t m_repair_unavailable{}; ///< Repairs that could not proceed.
    std::uint64_t m_output_failures{}; ///< Exceptions from local output writes.
    std::uint64_t m_output_dropped{};  ///< Application messages dropped after
                                       ///< an output became unavailable.
    std::uint64_t m_pending_discarded{}; ///< Pending messages lost on shutdown.
    std::uint64_t m_shutdown_failures{}; ///< Errors during shutdown.
    /// Rejections by parse, frame-size, and envelope checks.
    std::uint64_t m_invalid_envelopes{};
    /// Accepted incarnation replacements for a peer that still had a record.
    std::uint64_t m_incarnation_changes{};
    /// Times a silent peer became suspected. Not a current gauge or a failure.
    std::uint64_t m_peers_suspected{};
    /// Times a silent peer was removed from the local membership view.
    std::uint64_t m_peers_expired{};
    /// Replay passes triggered for joins or rejoins. Not remote receipt.
    std::uint64_t m_replays_sent{};
    bool m_ready{}; ///< Local readiness, not a remote acknowledgement.
    bool m_shutdown_started{};  ///< Shutdown has been requested.
    bool m_shutdown_complete{}; ///< Network workers and handlers have stopped.
  };

  /**
   * @brief Dmn_DMesgNet constructor.
   *
   * Create a network-aware DMesg instance that can read/write serialized
   * DMesgPb messages through Dmn_Io handlers using default options. With both
   * endpoints present, heartbeat ticks drive local readiness; otherwise the
   * node starts locally ready without running election.
   *
   * @param name           Identification name for this DMesgNet instance.
   * @param input_handler  Optional input handler to receive inbound serialized
   * DMesgPb messages (std::string). If nullptr, no
   * input processing is started.
   * @param output_handler Optional output handler to send outbound serialized
   * DMesgPb messages (std::string). If nullptr, no
   * network sends are performed.
   * @throws std::runtime_error if the input worker fails to start.
   */
  explicit Dmn_DMesgNet(
      std::string_view name,
      std::shared_ptr<Dmn_Io<std::string>> input_handler = nullptr,
      std::shared_ptr<Dmn_Io<std::string>> output_handler = nullptr);

  /**
   * @brief Construct a node with explicit options.
   *
   * @param name Node identifier.
   * @param input_handler Optional inbound endpoint.
   * @param output_handler Optional outbound endpoint.
   * @param options Resource limits and optional heartbeat factory.
   * @throws std::invalid_argument if a limit is zero or the heartbeat factory
   * returns null.
   * @throws std::runtime_error if the input worker fails to start.
   */
  Dmn_DMesgNet(std::string_view name,
               std::shared_ptr<Dmn_Io<std::string>> input_handler,
               std::shared_ptr<Dmn_Io<std::string>> output_handler,
               Options options);

  /**
   * @brief Shut down the network bridge and release its resources.
   *
   * Callers must ensure that no other thread is using the object during
   * destruction.
   */
  virtual ~Dmn_DMesgNet() noexcept;

  Dmn_DMesgNet(const Dmn_DMesgNet &obj) = delete;
  Dmn_DMesgNet &operator=(const Dmn_DMesgNet &obj) = delete;
  Dmn_DMesgNet(Dmn_DMesgNet &&obj) = delete;
  Dmn_DMesgNet &operator=(Dmn_DMesgNet &&obj) = delete;

  /**
   * @brief Replace the outbound transport and re-enable network writes.
   *
   * A failed output is not retried until this method installs a handler.
   * Passing nullptr disables outbound writes. Any write already in progress
   * may finish on the previous handler. Installing an output schedules a
   * pending-queue flush when locally ready; this call does not wait for it.
   *
   * @param outputHandler New outbound transport, or nullptr to disable output.
   * @return false if shutdown has begun; otherwise true.
   */
  auto
  setOutputHandler(std::shared_ptr<Dmn_Io<std::string>> outputHandler) -> bool;

  /**
   * @brief Sample local error counters and readiness.
   *
   * A successful local write is not evidence of remote receipt or application.
   *
   * @return Thread-safe, independently sampled status fields.
   */
  [[nodiscard]] auto getStatus() const noexcept -> Status;

  /**
   * @brief Stop network workers and handlers and discard unsent pending data.
   *
   * This operation is idempotent and waits for in-flight work. Do not call it
   * from a DMesgNet handler, transport callback, or its own async context.
   * It may block if a transport callback does not return. Input shutdown and
   * final heartbeat errors are recorded in Status, even if cleanup completes.
   * If the input transport's shutdownUnblocksRead() is true, the owned input
   * reader is joined and is not cancelled. A pipe read throws after shutdown
   * returns, and Darwin pthread_cancel during that unwind is SIGTRAP. A
   * transport that leaves read() blocked, such as Dmn_Socket, is still
   * cancelled and joined. Local DMesg handlers remain owned by the object
   * until they are closed or the object is destroyed.
   *
   * @throws std::exception if cleanup cannot complete; a later call may retry.
   */
  void shutdown();

protected:
  /**
   * @brief Reconcile system-level information from a remote DMesgPb message.
   *
   * This method updates local view of the cluster (master id, neighbor list,
   * timestamps, etc.) based on information contained in dmesgpb_other. It is
   * applies the local election heuristic and updates the observed membership
   * list. Call only in the DMesgNet async context with a validated sys message;
   * the resulting view does not guarantee agreement between nodes.
   *
   * @param dmesgpb_other DMesgPb message received from a remote node.
   */
  void reconciliateDMesgPbSys(const dmn::DMesgPb &dmesgpb_other);

  /**
   * @brief Return the internal per-topic last-published message cache.
   *
   * Overrides @c Dmn_DMesg::getLastTopicCacheInternal() to return the
   * network layer's own cache (@c m_topic_last_dmesgpb) rather than the
   * base-class cache, so that heartbeat and reconciliation logic use the
   * network view. Access is serialized by the DMesgNet async context.
   *
   * @return Reference to the network layer's topic-to-last-message map.
   */
  auto getLastTopicCacheInternal()
      -> std::unordered_map<std::string, dmn::DMesgPb> & override;

private:
  /**
   * @brief Create the input worker and handlers; the constructor starts the
   *        worker after heartbeat initialization.
   */
  void createInputHandlerProc();

  /**
   * @brief Register the internal publish-subscriber handler that forwards
   *         outbound local messages to @c m_output_handler.
   */
  void createSubscriptHandler();

  /**
   * @brief Create the heartbeat source or set the local-only readiness state.
   *
   * Called during construction. With both endpoints, the source schedules
   * election and heartbeat work on the DMesgNet async context. Otherwise,
   * the node becomes locally ready without starting a heartbeat source.
   */
  void createTimerProc();

  /**
   * @brief Drain queued outbound messages in publication order.
   *
   * Call in the DMesgNet async context while locally ready. A failed write
   * leaves that message and later messages queued for a subsequent retry.
   */
  void sendPendingOutboundQueueMessage();

  /**
   * @brief Retain an outbound message if both pending limits permit it.
   *
   * Called only in the DMesgNet async context.
   *
   * @param message Message to queue; overflow is recorded in local status.
   */
  void enqueuePendingOutboundMessage(const dmn::DMesgPb &message);

  /**
   * @brief Send one payload unless shutdown or an output failure has disabled
   *        outbound writes.
   *
   * A successful write only indicates local transport acceptance.
   *
   * @param payload Serialized message to write.
   * @param duringShutdown Allow the final heartbeat after shutdown starts.
   * @return True if the local output write completed without an exception.
   */
  auto writeOutput(const std::string &payload,
                   bool duringShutdown = false) noexcept -> bool;

  /**
   * @brief Check whether an output handler is installed and has not failed.
   *
   * @return True if output is currently available; this is a snapshot and does
   * not guarantee a subsequent write will succeed.
   */
  [[nodiscard]] auto hasOutputHandler() const -> bool;

  /**
   * @brief Count a rejected inbound envelope and rate-limit its log line.
   *
   * Always increments the aggregate rejection counter. Logging uses
   * dmn-debug.hpp and emits at most one line per peer identifier per
   * heartbeat interval. An empty identifier is logged without one. Call only
   * from the input worker.
   *
   * @param peerId Sender identifier, or empty when the frame has none.
   * @param reason Short rejection reason; it must not contain secrets.
   */
  void recordInvalidEnvelope(std::string_view peerId, std::string_view reason);

  /**
   * @brief Local membership transition for one remote sys node.
   */
  enum class MembershipDecision {
    kJoin,      ///< No retained incarnation for this identifier.
    kRejoin,    ///< Current record replaced by an unseen pair.
    kHeartbeat, ///< Same pair as the current record.
    kRecreate,  ///< Same retained pair after the record was removed.
    kIgnore,    ///< Superseded pair; no membership or election change.
    kDestroyed  ///< Remove the current record regardless of incarnation.
  };

  /**
   * @brief Current membership record for one remote peer.
   */
  struct MembershipRecord {
    std::uint64_t m_incarnation{}; ///< Latest accepted incarnation.
    std::size_t m_silent_ticks{};  ///< Delivered ticks since last refresh.
    bool m_suspected{};            ///< Silence reached the expiry threshold.
  };

  /**
   * @brief Classify a remote sys node against the local membership view.
   *
   * Incarnations are unordered. A pair already in the seen-ledger is not a
   * new boot. Call only from the DMesgNet async context.
   *
   * @param other Remote sys node to classify.
   * @return The membership transition for this message.
   */
  [[nodiscard]] auto classifyMembership(const dmn::DMesgSysNodePb &other) const
      -> MembershipDecision;

  /**
   * @brief Apply an accepted membership transition to the local view.
   *
   * Ignored messages are not committed. Destroyed removes the current record
   * but retains the latest incarnation and seen-ledger pair. Call only from
   * the DMesgNet async context.
   *
   * @param other Remote sys node.
   * @param decision Classification from classifyMembership().
   */
  void commitMembership(const dmn::DMesgSysNodePb &other,
                        MembershipDecision decision);

  /**
   * @brief Remove one peer from the current membership record and nodelist.
   *
   * The retained latest incarnation and seen-ledger entry are left in place.
   *
   * @param identifier Peer identifier to remove.
   */
  void eraseMembership(std::string_view identifier);

  /**
   * @brief Insert or replace one nodelist entry from a remote sys node.
   *
   * @param other Remote sys node to store.
   */
  void upsertNodelist(const dmn::DMesgSysNodePb &other);

  /**
   * @brief Advance silence counters for one delivered heartbeat tick.
   *
   * No-op when either liveness option is zero. Suspicion and removal change
   * only the local view.
   */
  void advanceMembershipLiveness();

  /**
   * @brief Count and, when master, broadcast one join replay pass.
   *
   * An absent output handler or empty cache sends nothing and is not an
   * output failure. Call only from the DMesgNet async context.
   */
  void noteReplayPass();

  /**
   * @brief Report whether a pair is still inside the seen-ledger window.
   *
   * @param identifier Peer identifier.
   * @param incarnation Incarnation token, including the legacy zero value.
   * @return True if the pair has not been evicted.
   */
  [[nodiscard]] auto hasSeenPair(std::string_view identifier,
                                 std::uint64_t incarnation) const -> bool;

  /**
   * @brief Append a newly accepted pair, evicting the oldest at capacity.
   *
   * @param identifier Peer identifier.
   * @param incarnation Newly accepted incarnation token.
   */
  void rememberSeenPair(const std::string &identifier,
                        std::uint64_t incarnation);

  /**
   * Constructor-initialized members.
   */
  std::string m_name{}; ///< Instance name.
  Options m_options{};  ///< Resource limits.
  std::shared_ptr<Dmn_Io<std::string>>
      m_input_handler{}; ///< Inbound I/O handler.
  std::shared_ptr<Dmn_Io<std::string>>
      m_output_handler{};          ///< Outbound I/O handler.
  const bool m_election_enabled{}; ///< Both endpoints existed at construction.
  mutable std::mutex m_output_mutex{};
  std::condition_variable m_output_setters_idle{};
  std::size_t m_output_setters{};
  std::uint64_t m_output_generation{};
  bool m_output_failed{};

  /**
   * Internal runtime state and helper objects.
   */
  std::unique_ptr<dmn::Dmn_Proc>
      m_input_proc{}; ///< Input reader. Joined without cancel when
                      ///< shutdownUnblocksRead() is true; otherwise cancelled.
  Dmn_DMesg::HandlerType
      m_subscript_handler{}; ///< Subscriber handler for local messages.
  Dmn_DMesg::HandlerType m_write_handler{}; ///< Handler for write operations.
  Dmn_DMesg::HandlerType
      m_sys_handler{}; ///< Handler for system (heartbeat) messages.
  std::unique_ptr<Heartbeat> m_timer_proc{}; ///< Heartbeat timer.

  dmn::DMesgPb
      m_sys{}; ///< Local system DMesgPb (node identity, neighbor list).
  long long m_master_pending_counter{}; ///< Cycles spent waiting for a master
                                        ///< acknowledgement.
  long long m_master_sync_pending_counter{}; ///< Cycles spent waiting for
                                             ///< master synchronisation.
  struct timeval m_last_remote_master_timestamp {
  }; ///< Timestamp of the last received
     ///< master heartbeat.
  std::unordered_map<std::string, dmn::DMesgPb>
      m_topic_last_dmesgpb{}; ///< Last published message per topic.
  std::deque<dmn::DMesgPb>
      m_outbound_pending_dmesgpb{}; ///< Pending messages in publication order.
  std::size_t m_pending_bytes{};    ///< Serialized size of pending messages.

  std::atomic<std::uint64_t> m_malformed_input{};
  std::atomic<std::uint64_t> m_invalid_input{};
  std::atomic<std::uint64_t> m_oversized_input{};
  std::atomic<std::uint64_t> m_input_failures{};
  std::atomic<std::uint64_t> m_pending_overflow{};
  std::atomic<std::uint64_t> m_repair_unavailable{};
  std::atomic<std::uint64_t> m_output_failures{};
  std::atomic<std::uint64_t> m_output_dropped{};
  std::atomic<std::uint64_t> m_pending_discarded{};
  std::atomic<std::uint64_t> m_shutdown_failures{};
  std::atomic<std::uint64_t> m_invalid_envelopes{};
  std::atomic<std::uint64_t> m_incarnation_changes{};
  std::atomic<std::uint64_t> m_peers_suspected{};
  std::atomic<std::uint64_t> m_peers_expired{};
  std::atomic<std::uint64_t> m_replays_sent{};
  /// Last rejection log time per peer identifier; empty key means no peer id.
  std::unordered_map<std::string, std::chrono::steady_clock::time_point>
      m_invalid_log_at{};

  std::atomic_flag m_ready{}; ///< Set once master election has completed and
                              ///< this node is ready.

  bool m_is_master{}; ///< True when this node is the elected master.
  /// Joins observed before this node is master, covered by one later pass.
  bool m_replay_pending{};
  static constexpr std::size_t s_seenLedgerCapacity{64};
  std::unordered_map<std::string, MembershipRecord> m_membership{};
  std::unordered_map<std::string, std::uint64_t> m_latest_incarnation{};
  std::deque<std::pair<std::string, std::uint64_t>> m_seen_ledger{};

  std::atomic<bool> m_shutdown{}; ///< True once shutdown has been requested.
  std::atomic<bool> m_shutdown_complete{};
  std::mutex m_shutdown_mutex{};
}; // class Dmn_DMesgNet

} // namespace dmn

#endif // DMN_DMESGNET_HPP_
