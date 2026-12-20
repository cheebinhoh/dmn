/**
 * Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved.
 *
 * @file dmn-dmesgnet.cpp
 * @brief Implementation of Dmn_DMesgNet — network-aware DMesg extension.
 *
 * This file provides the concrete implementation of the networked
 * DMesg layer. Key responsibilities handled here:
 *
 * - Constructor: initialises the local system DMesgPb (m_sys) with a
 *   creation timestamp and node identity, then wires up the subscriber
 *   handler, the optional input-reader thread, and the heartbeat timer.
 *
 * - createInputHandlerProc(): creates a background Dmn_Proc worker that
 *   reads serialised DMesgPb strings from the input Dmn_Io, discards empty or
 *   malformed payloads, and dispatches valid messages as sys (reconciliation),
 *   conflict, force-playback, or ordinary messages. Oversized socket datagrams
 *   are logged and discarded; other socket read errors are logged and stop the
 *   input worker.
 *
 * - createSubscriptHandler(): registers a Dmn_DMesgHandler that
 *   intercepts every locally published DMesgPb and serialises it to
 *   the output Dmn_Io (subject to the m_ready flag and the outbound
 *   pending queue).
 *
 * - createTimerProc(): installs a periodic heartbeat timer that drives
 *   the master-election state machine (MasterPending → Ready) and
 *   membership liveness. Join replay is triggered by membership events,
 *   not by a change in neighbour count.
 *
 * - reconciliateDMesgPbSys(): applies the remote node's system message
 *   to local state; updates master identity, resets election counters,
 *   and maintains the neighbour list.
 */

#include "dmn-dmesgnet.hpp"

#include "dmn-async.hpp"
#include "dmn-dmesg-pb-util.hpp"
#include "dmn-dmesg.hpp"
#include "dmn-io.hpp"
#include "dmn-proc.hpp"
#include "dmn-timer.hpp"

#include "proto/dmn-dmesg-body.pb.h"
#include "proto/dmn-dmesg-type.pb.h"

#include <cassert>
#include <chrono>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/time.h>
#include <system_error>
#include <utility>
#include <vector>

namespace dmn {

namespace {

/**
 * @brief Default heartbeat source backed by the one-second Dmn_Timer.
 *
 * DMesgNet owns this source; destroying it stops the timer and its callbacks.
 * The supplied tick schedules heartbeat work on the DMesgNet async context.
 */
class RealHeartbeat final : public Dmn_DMesgNet::Heartbeat {
public:
  /**
   * @brief Start the periodic timer with the supplied heartbeat callback.
   *
   * @param tick Callback invoked by each timer tick.
   */
  explicit RealHeartbeat(std::function<void()> tick)
      : m_timer{std::chrono::nanoseconds{DMN_DMESGNET_HEARTBEAT_IN_NS},
                std::move(tick)} {}

private:
  Dmn_Timer<std::chrono::nanoseconds> m_timer;
};

/**
 * @brief Check whether a protobuf timestamp has valid seconds and nanos.
 *
 * Used for system-node timestamps before they participate in reconciliation.
 * This checks the protobuf representation, not clock accuracy or ordering.
 *
 * @param timestamp Timestamp to validate.
 * @return True if seconds and nanos are within protobuf's valid ranges.
 */
auto isValidTimestamp(const google::protobuf::Timestamp &timestamp) -> bool {
  return timestamp.seconds() >= -62135596800LL &&
         timestamp.seconds() <= 253402300799LL && timestamp.nanos() >= 0 &&
         timestamp.nanos() < 1000000000;
}

/**
 * @brief Check the semantic envelope of a parsed inbound message.
 *
 * Call after parsing and before dispatch. Application messages must not use
 * the reserved system topic or body. System messages require a valid self
 * record, timestamps, state and state-consistent master identifier.
 * Validation does not authenticate the sender or establish delivery.
 *
 * @param message Parsed message to validate.
 * @return True if the message satisfies these network-envelope checks.
 */
auto isValidNetworkMessage(const DMesgPb &message) -> bool {
  if (!DMesgTypePb_IsValid(message.type()) ||
      message.type() == DMesgTypePb::INVALID) {
    return false;
  }

  if (message.type() != DMesgTypePb::sys) {
    return message.topic() != kDMesgSysIdentifier &&
           (!message.has_body() || !message.body().has_sys());
  }

  if (message.topic() != kDMesgSysIdentifier || !message.has_body() ||
      !message.body().has_sys() || !message.body().sys().has_self()) {
    return false;
  }

  const auto &self{message.body().sys().self()};
  if (self.identifier().empty() || !DMesgStatePb_IsValid(self.state()) ||
      self.state() == DMesgStatePb::Invalid ||
      !self.has_initializedtimestamp() || !self.has_updatedtimestamp() ||
      !isValidTimestamp(self.initializedtimestamp()) ||
      !isValidTimestamp(self.updatedtimestamp())) {
    return false;
  }

  return self.state() == DMesgStatePb::Ready ? !self.masteridentifier().empty()
                                             : self.masteridentifier().empty();
}

auto isMoreSenior(const DMesgSysNodePb &candidate,
                  const DMesgSysNodePb &incumbent) -> bool {
  const auto &candidateTime{candidate.initializedtimestamp()};
  const auto &incumbentTime{incumbent.initializedtimestamp()};
  if (candidateTime.seconds() != incumbentTime.seconds()) {
    return candidateTime.seconds() < incumbentTime.seconds();
  }

  if (candidateTime.nanos() != incumbentTime.nanos()) {
    return candidateTime.nanos() < incumbentTime.nanos();
  }

  return candidate.identifier() < incumbent.identifier();
}

auto invalidPeerId(const DMesgPb &message) -> std::string {
  if (message.type() == DMesgTypePb::sys && message.has_body() &&
      message.body().has_sys() && message.body().sys().has_self() &&
      !message.body().sys().self().identifier().empty()) {
    return message.body().sys().self().identifier();
  }

  if (!message.sourceidentifier().empty()) {
    return message.sourceidentifier();
  }

  return {};
}

auto generateIncarnation() -> std::uint64_t {
  std::random_device device;
  std::mt19937_64 engine{device()};
  std::uniform_int_distribution<std::uint64_t> distribution{1};

  return distribution(engine);
}

} // namespace

/**
 * @brief Construct a Dmn_DMesgNet instance and start background threads.
 *
 * Initialises the local sys DMesgPb (identity, timestamp, MasterPending state),
 * then creates the subscriber handler, input-reader proc, and heartbeat timer.
 *
 * @param name           Node identity string (also used as the handler name).
 * @param input_handler  Dmn_Io source for inbound serialised DMesgPb strings.
 * @param output_handler Dmn_Io sink for outbound serialised DMesgPb strings.
 */
Dmn_DMesgNet::Dmn_DMesgNet(std::string_view name,
                           std::shared_ptr<Dmn_Io<std::string>> input_handler,
                           std::shared_ptr<Dmn_Io<std::string>> output_handler)
    : Dmn_DMesgNet{name, std::move(input_handler), std::move(output_handler),
                   Options{}} {}

// Configure handlers before enabling heartbeat ticks or starting input.
Dmn_DMesgNet::Dmn_DMesgNet(std::string_view name,
                           std::shared_ptr<Dmn_Io<std::string>> input_handler,
                           std::shared_ptr<Dmn_Io<std::string>> output_handler,
                           Options options)
    : Dmn_DMesg{name}, m_name{name}, m_options{options},
      m_input_handler{std::move(input_handler)},
      m_output_handler{std::move(output_handler)},
      m_election_enabled{static_cast<bool>(m_input_handler) &&
                         static_cast<bool>(m_output_handler)} {
  if (!m_options.m_max_frame_bytes || !m_options.m_max_pending_messages ||
      !m_options.m_max_pending_bytes) {
    throw std::invalid_argument("Dmn_DMesgNet limits must be nonzero");
  }

  if (m_options.m_membership_expiry_ticks != 0 &&
      m_options.m_membership_removal_ticks != 0 &&
      m_options.m_membership_expiry_ticks >=
          m_options.m_membership_removal_ticks) {
    m_options.m_membership_expiry_ticks =
        Options::kDefaultMembershipExpiryTicks;
    m_options.m_membership_removal_ticks =
        Options::kDefaultMembershipRemovalTicks;
  }

  // Initialize the DMesgNet state
  struct timeval tval {};
  gettimeofday(&tval, nullptr);

  DMESG_PB_SET_MSG_TOPIC(this->m_sys, kDMesgSysIdentifier);
  DMESG_PB_SET_MSG_TYPE(this->m_sys, dmn::DMesgTypePb::sys);

  DMESG_PB_SYS_SET_TIMESTAMP_FROM_TV(this->m_sys, tval);

  auto *self = this->m_sys.mutable_body()->mutable_sys()->mutable_self();
  DMESG_PB_SYS_NODE_SET_INITIALIZEDTIMESTAMP_FROM_TV(self, tval);
  DMESG_PB_SYS_NODE_SET_UPDATEDTIMESTAMP_FROM_TV(self, tval);
  DMESG_PB_SYS_NODE_SET_IDENTIFIER(self, this->m_name);
  DMESG_PB_SYS_NODE_SET_STATE(self, dmn::DMesgStatePb::MasterPending);
  DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, "");
  self->set_incarnation(generateIncarnation());

  try {
    this->createSubscriptHandler();
    this->createInputHandlerProc();
    if (m_election_enabled && m_sys_handler) {
      m_sys_handler->write(this->m_sys);
    }

    this->createTimerProc();

    if (!m_election_enabled && m_sys_handler) {
      m_sys_handler->write(this->m_sys);
    }

    if (m_input_proc && !m_input_proc->exec()) {
      throw std::runtime_error("Dmn_DMesgNet input worker failed to start");
    }
  } catch (...) {
    shutdown();

    throw;
  }
}

/**
 * @brief Destructor: stops background procs, closes handlers, and sends a
 * final Destroyed heartbeat to the network output if available.
 */
Dmn_DMesgNet::~Dmn_DMesgNet() noexcept try {
  shutdown();
} catch (const std::exception &error) {
  std::cerr << "Dmn_DMesgNet[" << m_name
            << "]: shutdown failed: " << error.what() << '\n';
} catch (...) {
  std::cerr << "Dmn_DMesgNet[" << m_name
            << "]: shutdown failed with a non-standard exception\n";
}

// Stop new submissions and workers, drain queued work, then release handlers.
void Dmn_DMesgNet::shutdown() try {
  std::lock_guard shutdownLock{m_shutdown_mutex};
  if (m_shutdown_complete.load(std::memory_order_acquire)) {
    return;
  }

  // Release the input handler early: a Kafka handler may continue receiving
  // messages, including ones generated by this Dmn_DMesgNet, delaying teardown.

  {
    std::unique_lock outputLock{m_output_mutex};

    m_shutdown = true;
    m_output_setters_idle.wait(outputLock,
                               [this] { return m_output_setters == 0; });
  }

  if (m_input_handler) {
    try {
      m_input_handler->shutdown();
    } catch (const std::exception &error) {
      ++m_shutdown_failures;
      std::cerr << "Dmn_DMesgNet[" << m_name
                << "]: input shutdown failed: " << error.what() << '\n';
    }
  }

  // Pipe shutdown closes the FIFO before it returns, so the input reader has
  // already left pop() and is unwinding the runtime_error thrown by read().
  // Join that thread. Destroying the proc would pthread_cancel it during that
  // unwind, which Darwin reports as SIGTRAP. A socket read stays blocked, so
  // that reader is still cancelled by the reset below.
  if (m_input_proc && m_input_proc->isJoinable() && m_input_handler &&
      m_input_handler->shutdownUnblocksRead()) {
    try {
      static_cast<void>(m_input_proc->wait());
    } catch (const std::exception &error) {
      ++m_shutdown_failures;
      std::cerr << "Dmn_DMesgNet[" << m_name
                << "]: input reader join failed: " << error.what() << '\n';
    } catch (...) {
      ++m_shutdown_failures;
      std::cerr << "Dmn_DMesgNet[" << m_name
                << "]: input reader join failed with a non-standard "
                   "exception\n";
    }
  }

  m_input_proc.reset();
  m_timer_proc.reset();

  // The reset above cancels a reader that shutdown() did not unblock, then
  // joins it. That happens before the input handler is released so no
  // background thread can use m_write_handler after it is closed.
  if (m_input_handler) {
    m_input_handler.reset();
  }

  // Tasks already running may still use the internal handler proxies.
  this->addExecTaskWithWait([] {})->wait();

  // Now it is safe to close the write handler, since no thread should be
  // using it anymore.
  if (m_write_handler) {
    Dmn_DMesg::closeHandler(m_write_handler);
  }

  if (m_sys_handler) {
    Dmn_DMesg::closeHandler(m_sys_handler);
  }

  if (m_subscript_handler) {
    Dmn_DMesg::closeHandler(m_subscript_handler);
  }

  // Handler and input shutdown prevent new work; drain already queued tasks
  // before the network-specific members are destroyed.
  auto pendingWork{this->addExecTaskWithWait([this] {
    m_ready.clear();
    m_pending_discarded += m_outbound_pending_dmesgpb.size();
    m_outbound_pending_dmesgpb.clear();
    m_pending_bytes = 0;
  })};
  pendingWork->wait();

  if (hasOutputHandler()) {
    // Before destroying Dmn_DMesgNet, send a final heartbeat and relinquish
    // mastership if this node is the master.
    //
    // Do not use m_sys_handler here because it is already being destroyed and
    // an asynchronous send could delay teardown.
    struct timeval tval {};
    gettimeofday(&tval, nullptr);

    DMESG_PB_SET_MSG_SOURCEIDENTIFIER(this->m_sys, this->m_name);
    DMESG_PB_SET_MSG_SOURCEWRITEHANDLERIDENTIFIER(this->m_sys, this->m_name);

    auto *self = this->m_sys.mutable_body()->mutable_sys()->mutable_self();

    DMESG_PB_SYS_NODE_SET_STATE(self, dmn::DMesgStatePb::Destroyed);
    DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, "");
    DMESG_PB_SYS_NODE_SET_UPDATEDTIMESTAMP_FROM_TV(self, tval);

    std::string serialized_string{};
    this->m_sys.SerializeToString(&serialized_string);

    if (!writeOutput(serialized_string, true)) {
      ++m_shutdown_failures;
    }
  }

  m_shutdown_complete.store(true, std::memory_order_release);
} catch (const std::exception &error) {
  ++m_shutdown_failures;
  std::cerr << "Dmn_DMesgNet[" << m_name
            << "]: shutdown failed: " << error.what() << '\n';
  throw;
}

/**
 * @brief Create the background input-reader proc that reads serialised
 * DMesgPb strings from the input Dmn_Io, discards empty/malformed payloads,
 * and dispatches valid messages as sys, conflict, force-playback, or ordinary
 * messages. Oversized datagrams are logged and discarded; other socket read
 * errors are logged and stop the input worker.
 *
 * Also opens the internal write handler and the sys handler used for
 * publishing heartbeat sys messages. The constructor starts the proc after
 * initializing the heartbeat. Has no effect if m_input_handler is null.
 */
void Dmn_DMesgNet::createInputHandlerProc() {
  if (m_input_handler) {
    m_write_handler = Dmn_DMesg::openHandler(
        m_name,
        []([[maybe_unused]] const dmn::DMesgPb &) -> bool { return false; },
        []([[maybe_unused]] dmn::DMesgPb dmesgPbWrite) -> void {});

    m_input_proc =
        std::make_unique<Dmn_Proc>(m_name + "_inputProc", [this]() -> void {
          while (this->m_input_handler && !m_shutdown) {
            dmn::DMesgPb dmesgpb_read{};

            std::optional<std::string> data{};
            try {
              data = this->m_input_handler->read();
            } catch (const std::system_error &error) {
              if (m_shutdown) {
                break;
              }

              if (error.code() == std::errc::message_size) {
                ++m_oversized_input;
                recordInvalidEnvelope({}, "oversized");

                continue;
              }

              ++m_input_failures;
              std::cerr << "Dmn_DMesgNet[" << m_name
                        << "]: input read failed: " << error.what() << '\n';

              break;
            } catch (const std::exception &error) {
              if (!m_shutdown) {
                ++m_input_failures;
                std::cerr << "Dmn_DMesgNet[" << m_name
                          << "]: input read failed: " << error.what() << '\n';
              }

              break;
            }

            if (m_shutdown) {
              break;
            }

            Dmn_Proc::yield();

            if (data) {
              if (data->size() > m_options.m_max_frame_bytes) {
                ++m_oversized_input;
                recordInvalidEnvelope({}, "oversized");

                continue;
              }

              if (data->empty() || !dmesgpb_read.ParseFromString(*data)) {
                ++m_malformed_input;
                recordInvalidEnvelope({}, "malformed");

                continue;
              }

              if (!isValidNetworkMessage(dmesgpb_read)) {
                ++m_invalid_input;
                recordInvalidEnvelope(invalidPeerId(dmesgpb_read), "invalid");

                continue;
              }

              // Shared transports may deliver our own writes back. Outbound
              // messages are stamped with this node's source write-handler
              // identifier so that read-back can be ignored. That echo is not
              // self-impersonation: the protocol does not assume the transport
              // suppresses local writes.
              if (dmesgpb_read.sourcewritehandleridentifier() == this->m_name) {
                continue;
              }

              if (dmesgpb_read.type() == dmn::DMesgTypePb::sys &&
                  dmesgpb_read.body().sys().self().identifier() == m_name) {
                ++m_invalid_input;
                recordInvalidEnvelope(m_name, "self-impersonation");

                continue;
              }

              if (dmesgpb_read.type() == dmn::DMesgTypePb::sys) {
                DMN_ASYNC_CALL_WITH_CAPTURE(
                    {
                      if (m_shutdown.load(std::memory_order_acquire)) {
                        return;
                      }

                      this->reconciliateDMesgPbSys(dmesgpb_read);
                    },
                    this, dmesgpb_read);
              } else if (dmesgpb_read.conflict()) {
                auto lastMesgPb{
                    this->getTopicLastMessage(dmesgpb_read.topic())};
                if (!lastMesgPb || !hasOutputHandler()) {
                  ++m_repair_unavailable;
                  std::cerr << "Dmn_DMesgNet[" << m_name
                            << "]: conflict repair unavailable\n";

                  continue;
                }

                DMN_ASYNC_CALL_WITH_CAPTURE(
                    {
                      if (m_shutdown.load(std::memory_order_acquire)) {
                        return;
                      }

                      if (m_is_master) {
                        std::string serialized_string{};

                        DMESG_PB_SET_MSG_PLAYBACK(dmesgpbForce, true);
                        DMESG_PB_SET_MSG_FORCE(dmesgpbForce, true);

                        dmesgpbForce.SerializeToString(&serialized_string);
                        writeOutput(serialized_string);
                      }
                    },
                    this, dmesgpbForce = *lastMesgPb);
              } else if (dmesgpb_read.force() && dmesgpb_read.playback()) {
                bool ok{m_write_handler->writeAndCheckConflict(dmesgpb_read)};
                if (ok) {
                  DMN_ASYNC_CALL_WITH_CAPTURE(
                      {
                        if (m_shutdown.load(std::memory_order_acquire)) {
                          return;
                        }

                        m_topic_last_dmesgpb[dmesgpb_read.topic()] =
                            dmesgpb_read;
                      },
                      this, dmesgpb_read);
                } else {
                  ++m_repair_unavailable;
                  std::cerr << "Dmn_DMesgNet[" << m_name
                            << "]: force playback was rejected\n";
                }
              } else {
                // Mark inbound application messages so the network subscriber
                // does not forward them back to the output.
                DMESG_PB_SET_MSG_SOURCEWRITEHANDLERIDENTIFIER(dmesgpb_read,
                                                              this->m_name);

                auto lastMesgPb{
                    this->getTopicLastMessage(dmesgpb_read.topic())};
                if (lastMesgPb && lastMesgPb->runningcounter() >=
                                      dmesgpb_read.runningcounter()) {
                  DMESG_PB_SET_MSG_CONFLICT(dmesgpb_read, true);
                }

                bool ok{m_write_handler->writeAndCheckConflict(dmesgpb_read)};

                if (ok) {
                  DMN_ASYNC_CALL_WITH_CAPTURE(
                      {
                        if (m_shutdown.load(std::memory_order_acquire)) {
                          return;
                        }

                        m_topic_last_dmesgpb[dmesgpb_read.topic()] =
                            dmesgpb_read;
                      },
                      this, dmesgpb_read);
                } else {
                  if (!lastMesgPb || !hasOutputHandler()) {
                    ++m_repair_unavailable;
                    std::cerr << "Dmn_DMesgNet[" << m_name
                              << "]: conflict repair unavailable\n";

                    continue;
                  }

                  DMN_ASYNC_CALL_WITH_CAPTURE(
                      {
                        if (m_shutdown.load(std::memory_order_acquire)) {
                          return;
                        }

                        DMESG_PB_SET_MSG_CONFLICT(dmesgpb_read, true);

                        std::string serialized_string{};
                        dmesgpb_read.SerializeToString(&serialized_string);
                        if (!writeOutput(serialized_string)) {
                          return;
                        }

                        DMESG_PB_SET_MSG_PLAYBACK(dmesgpbForce, true);
                        DMESG_PB_SET_MSG_FORCE(dmesgpbForce, true);

                        dmesgpbForce.SerializeToString(&serialized_string);
                        writeOutput(serialized_string);
                      },
                      this, dmesgpb_read, dmesgpbForce = *lastMesgPb);
                }
              } /* else (dmesgpb_read.type() == dmn::DMesgTypePb::sys) */
            }
          }
        });

    m_sys_handler = Dmn_DMesg::openHandler(
        m_name + "_sys",
        []([[maybe_unused]] const dmn::DMesgPb &dmesgpb) -> bool {
          return false;
        },
        nullptr, Dmn_DMesg::kHandlerConfig_Default);
  }
}

/**
 * @brief Register the subscriber handler that forwards all locally published
 * DMesgPb messages (including sys) to the network output Dmn_Io.
 *
 * Messages originating from this node's own write handler are filtered out
 * to avoid echoing inbound network messages back to the network.
 */
void Dmn_DMesgNet::createSubscriptHandler() {
  auto handlerConfig{Dmn_DMesg::kHandlerConfig_Default};
  handlerConfig[std::string{Dmn_DMesg::kHandlerConfig_IncludeSys}] = "yes";
  handlerConfig[std::string{Dmn_DMesg::kHandlerConfig_NoTopicFilter}] = "yes";

  // Subscribe to all local DMesg topics (including sys messages) and
  // forward each message to the network output handler. Messages that
  // originated from this node's own write handler are skipped to avoid
  // echoing inbound network messages back to the network.
  m_subscript_handler = Dmn_DMesg::openHandler(
      m_name + "_sub",
      [this](const dmn::DMesgPb &dmesgPb) -> bool {
        return dmesgPb.sourcewritehandleridentifier() != this->m_name;
      },
      [this](dmn::DMesgPb dmesgPbWrite) -> void {
        if (hasOutputHandler()) {
          DMN_ASYNC_CALL_WITH_CAPTURE(
              {
                if (m_shutdown.load(std::memory_order_acquire)) {
                  return;
                }

                std::string serialized_string{};

                // set the source, so that we can skip it if the
                // data is read back over the input Dmn_Io.
                //
                // FIXME: shall we generate UUID internally to guarantee
                // uniqueness across networked nodes or global Internet?
                //
                // This is point we check if outgoing is in conflict
                // for the message stream with the identifier.
                DMESG_PB_SET_MSG_SOURCEWRITEHANDLERIDENTIFIER(dmesgPbWrite,
                                                              this->m_name);

                bool ready{m_ready.test(std::memory_order_relaxed)};
                if (ready || dmesgPbWrite.type() == dmn::DMesgTypePb::sys) {
                  if (dmesgPbWrite.type() != dmn::DMesgTypePb::sys) {
                    this->sendPendingOutboundQueueMessage();
                    if (!m_outbound_pending_dmesgpb.empty()) {
                      enqueuePendingOutboundMessage(dmesgPbWrite);

                      return;
                    }
                  }

                  dmesgPbWrite.SerializeToString(&serialized_string);
                  if (!writeOutput(serialized_string)) {
                    if (dmesgPbWrite.type() != DMesgTypePb::sys) {
                      ++m_output_dropped;
                      std::cerr << "Dmn_DMesgNet[" << m_name
                                << "]: outbound message was not written\n";
                    }

                    return;
                  }

                  if (dmesgPbWrite.type() != dmn::DMesgTypePb::sys) {
                    m_topic_last_dmesgpb[dmesgPbWrite.topic()] = dmesgPbWrite;
                  } else if (ready) {
                    this->sendPendingOutboundQueueMessage();
                  }
                } else {
                  enqueuePendingOutboundMessage(dmesgPbWrite);
                }
              },
              this, dmesgPbWrite);
        } else {
          std::lock_guard lock{m_output_mutex};

          if (m_output_failed && dmesgPbWrite.type() != DMesgTypePb::sys) {
            ++m_output_dropped;
            std::cerr << "Dmn_DMesgNet[" << m_name
                      << "]: outbound message skipped after output failure\n";
          }
        }
      },
      handlerConfig);

  m_subscript_handler->setConflictCallbackTask(
      []([[maybe_unused]] Dmn_DMesgHandler &handler,
         const dmn::DMesgPb) -> void {});
}

/**
 * @brief Install the periodic heartbeat timer that drives master-election.
 *
 * Each tick sends a sys heartbeat and advances the election state machine:
 * MasterPending → Ready (self-elect) after
 * DMN_DMESGNET_MASTERPENDING_MAX_COUNTER ticks. In Ready state, if the remote
 * master is silent for DMN_DMESGNET_MASTERSYNC_MAX_COUNTER ticks, the node
 * reverts to MasterPending.
 *
 * If either input or output is absent, the node transitions directly to Ready.
 */
void Dmn_DMesgNet::createTimerProc() {
  if (m_election_enabled) {
    // Periodic heartbeat timer that drives master election.
    // When in MasterPending state the counter increments each tick; once it
    // reaches DMN_DMESGNET_MASTERPENDING_MAX_COUNTER the node self-elects as
    // master (transitions to Ready and sets its own identifier as master).
    // When in Ready state but following a remote master, a separate sync
    // counter tracks how long the master has been silent; when it reaches
    // DMN_DMESGNET_MASTERSYNC_MAX_COUNTER the node reverts to MasterPending.
    auto tick = [this]() -> void {
      if (m_shutdown.load(std::memory_order_acquire)) {
        return;
      }

      this->addExecTask([this]() -> void {
        if (m_shutdown.load(std::memory_order_acquire)) {
          return;
        }

        if (this->m_sys.body().sys().self().state() ==
            dmn::DMesgStatePb::MasterPending) {
          this->m_master_pending_counter++;

          if (this->m_master_pending_counter >=
              DMN_DMESGNET_MASTERPENDING_MAX_COUNTER) {
            this->m_master_pending_counter = 0;

            auto *self =
                this->m_sys.mutable_body()->mutable_sys()->mutable_self();
            DMESG_PB_SYS_NODE_SET_STATE(self, dmn::DMesgStatePb::Ready);
            DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, this->m_name);

            struct timeval tval {};
            gettimeofday(&tval, nullptr);

            DMESG_PB_SYS_NODE_SET_UPDATEDTIMESTAMP_FROM_TV(self, tval);

            m_ready.test_and_set(std::memory_order_relaxed);
            m_ready.notify_all();
          }
        } else if (this->m_sys.body().sys().self().state() ==
                   dmn::DMesgStatePb::Ready) {
          if (this->m_sys.body().sys().self().masteridentifier() !=
              this->m_sys.body().sys().self().identifier()) {
            this->m_master_sync_pending_counter++;

            if (this->m_master_sync_pending_counter >=
                DMN_DMESGNET_MASTERSYNC_MAX_COUNTER) {
              this->m_master_sync_pending_counter = 0;
              this->m_last_remote_master_timestamp = {};

              auto *self =
                  this->m_sys.mutable_body()->mutable_sys()->mutable_self();

              DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, "");
              DMESG_PB_SYS_NODE_SET_STATE(self,
                                          dmn::DMesgStatePb::MasterPending);

              m_ready.clear(std::memory_order_relaxed);
            }
          }
        }

        this->advanceMembershipLiveness();
        this->m_sys_handler->write(this->m_sys);

        m_is_master = this->m_sys.body().sys().self().masteridentifier() ==
                      this->m_sys.body().sys().self().identifier();
        if (m_is_master && m_replay_pending) {
          noteReplayPass();
          m_replay_pending = false;
        }
      });
    };
    if (m_options.m_heartbeat_factory) {
      m_timer_proc = m_options.m_heartbeat_factory(std::move(tick));
      if (!m_timer_proc) {
        throw std::invalid_argument("heartbeat factory returned null");
      }
    } else {
      m_timer_proc = std::make_unique<RealHeartbeat>(std::move(tick));
    }
  } else {
    auto *self = this->m_sys.mutable_body()->mutable_sys()->mutable_self();
    DMESG_PB_SYS_NODE_SET_STATE(self, dmn::DMesgStatePb::Ready);
    DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, this->m_name);
    m_ready.test_and_set(std::memory_order_relaxed);
    m_ready.notify_all();
  }
}

/**
 * @brief Return a mutable reference to the net-layer per-topic last-message
 * cache.
 */
auto Dmn_DMesgNet::getLastTopicCacheInternal()
    -> std::unordered_map<std::string, dmn::DMesgPb> & {
  return this->m_topic_last_dmesgpb;
}

/**
 * @brief Flush all queued outbound messages that were deferred while the node
 * was not yet ready (m_ready not set).
 *
 * Called in the async context while ready. If output is unavailable or a write
 * fails, unsent entries remain queued for a later attempt.
 */
void Dmn_DMesgNet::sendPendingOutboundQueueMessage() {
  assert(m_ready.test());

  if (hasOutputHandler() && !m_shutdown.load(std::memory_order_acquire)) {
    while (!m_outbound_pending_dmesgpb.empty()) {
      auto &dmesgPb{m_outbound_pending_dmesgpb.front()};
      std::string serialized_string{};

      dmesgPb.SerializeToString(&serialized_string);
      if (!writeOutput(serialized_string)) {
        return;
      }

      if (dmesgPb.type() != dmn::DMesgTypePb::sys) {
        m_topic_last_dmesgpb[dmesgPb.topic()] = dmesgPb;
      }

      m_pending_bytes -= dmesgPb.ByteSizeLong();
      m_outbound_pending_dmesgpb.pop_front();
    }
  }
}

// Apply count and serialized-byte limits to the async-context pending queue.
void Dmn_DMesgNet::enqueuePendingOutboundMessage(const DMesgPb &message) {
  const auto bytes{message.ByteSizeLong()};
  if (m_outbound_pending_dmesgpb.size() >= m_options.m_max_pending_messages ||
      bytes > m_options.m_max_pending_bytes - m_pending_bytes) {
    ++m_pending_overflow;
    std::cerr << "Dmn_DMesgNet[" << m_name
              << "]: pending outbound queue is full\n";

    return;
  }

  m_outbound_pending_dmesgpb.push_back(message);
  m_pending_bytes += bytes;
}

// Snapshot the handler so replacing it cannot invalidate a write in progress.
auto Dmn_DMesgNet::writeOutput(const std::string &payload,
                               bool duringShutdown) noexcept -> bool {
  std::shared_ptr<Dmn_Io<std::string>> outputHandler;
  std::uint64_t outputGeneration{};

  {
    std::lock_guard lock{m_output_mutex};

    if (m_output_failed ||
        (!duringShutdown && m_shutdown.load(std::memory_order_acquire))) {
      return false;
    }

    outputHandler = m_output_handler;
    outputGeneration = m_output_generation;
  }

  if (!outputHandler) {
    return false;
  }

  const auto markOutputFailed = [this, outputGeneration]() {
    ++m_output_failures;
    std::lock_guard lock{m_output_mutex};

    if (m_output_generation == outputGeneration) {
      m_output_failed = true;
    }
  };

  try {
    outputHandler->write(payload);

    return true;
  } catch (const std::exception &error) {
    markOutputFailed();

    std::cerr << "Dmn_DMesgNet[" << m_name
              << "]: output write failed: " << error.what() << '\n';
  } catch (...) {
    markOutputFailed();

    std::cerr << "Dmn_DMesgNet[" << m_name
              << "]: output write failed with a non-standard exception\n";
  }

  return false;
}

// Install the transport and schedule a retry without waiting for the flush.
auto Dmn_DMesgNet::setOutputHandler(
    std::shared_ptr<Dmn_Io<std::string>> outputHandler) -> bool {
  if (m_shutdown.load(std::memory_order_acquire)) {
    return false;
  }

  const bool enablingOutput{static_cast<bool>(outputHandler)};

  {
    std::lock_guard lock{m_output_mutex};

    if (m_shutdown.load(std::memory_order_acquire)) {
      return false;
    }

    m_output_handler = std::move(outputHandler);
    ++m_output_generation;
    m_output_failed = false;

    if (enablingOutput) {
      ++m_output_setters;
    }
  }

  if (enablingOutput) {
    // Shutdown waits for submissions to finish before its async drain barrier.
    const auto finishSubmission = [this] {
      std::lock_guard lock{m_output_mutex};

      if (--m_output_setters == 0) {
        m_output_setters_idle.notify_all();
      }
    };

    try {
      this->addExecTask([this] {
        if (!m_shutdown.load(std::memory_order_acquire) && m_ready.test()) {
          sendPendingOutboundQueueMessage();
        }
      });
    } catch (...) {
      finishSubmission();

      throw;
    }

    finishSubmission();
  }

  return true;
}

// Check availability under the same mutex used to replace or disable output.
auto Dmn_DMesgNet::hasOutputHandler() const -> bool {
  std::lock_guard lock{m_output_mutex};

  return static_cast<bool>(m_output_handler) && !m_output_failed;
}

// Count every rejected envelope. Logging is rate-bounded on the input worker.
void Dmn_DMesgNet::recordInvalidEnvelope(std::string_view peerId,
                                         std::string_view reason) {
  ++m_invalid_envelopes;

  const auto now{std::chrono::steady_clock::now()};
  const auto interval{std::chrono::nanoseconds{DMN_DMESGNET_HEARTBEAT_IN_NS}};
  const std::string key{peerId};
  const auto previous{m_invalid_log_at.find(key)};
  if (previous != m_invalid_log_at.end() && now - previous->second < interval) {
    return;
  }

  m_invalid_log_at[key] = now;
  if (peerId.empty()) {
    DMN_DEBUG_PRINT(std::cerr << "Dmn_DMesgNet[" << m_name
                              << "]: discarded invalid envelope: " << reason
                              << '\n');

    return;
  }

  DMN_DEBUG_PRINT(std::cerr << "Dmn_DMesgNet[" << m_name
                            << "]: discarded invalid envelope from " << peerId
                            << ": " << reason << '\n');
}

// Sample independent atomics; fields may represent different instants.
auto Dmn_DMesgNet::getStatus() const noexcept -> Status {
  return {m_malformed_input.load(),   m_invalid_input.load(),
          m_oversized_input.load(),   m_input_failures.load(),
          m_pending_overflow.load(),  m_repair_unavailable.load(),
          m_output_failures.load(),   m_output_dropped.load(),
          m_pending_discarded.load(), m_shutdown_failures.load(),
          m_invalid_envelopes.load(), m_incarnation_changes.load(),
          m_peers_suspected.load(),   m_peers_expired.load(),
          m_replays_sent.load(),      m_ready.test(),
          m_shutdown.load(),          m_shutdown_complete.load()};
}

/**
 * @brief Apply a received remote sys message to the local election state.
 *
 * Handles the following transitions:
 *  - MasterPending + remote Ready → adopt remote master, transition to Ready.
 *  - Ready + known master relinquishes → revert to MasterPending.
 *  - Ready + conflicting master claim → defer to the node with the earlier
 *    initialised timestamp (higher seniority).
 * Also maintains the local nodelist (add/update/remove entries).
 *
 * @param dmesgpb_other The remote sys DMesgPb received from the network.
 */
void Dmn_DMesgNet::reconciliateDMesgPbSys(const dmn::DMesgPb &dmesgpb_other) {
  auto other{dmesgpb_other.body().sys().self()};
  auto *self = this->m_sys.mutable_body()->mutable_sys()->mutable_self();
  const auto decision{classifyMembership(other)};
  if (decision == MembershipDecision::kIgnore) {
    return;
  }

  struct timeval tval {};
  gettimeofday(&tval, nullptr);

  if (m_election_enabled && self->state() == dmn::DMesgStatePb::MasterPending &&
      other.state() == dmn::DMesgStatePb::Ready) {
    assert(self->masteridentifier().empty());
    assert(!other.masteridentifier().empty());

    DMESG_PB_SYS_NODE_SET_STATE(self, dmn::DMesgStatePb::Ready);
    DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, other.masteridentifier());

    DMESG_PB_SYS_NODE_SET_UPDATEDTIMESTAMP_FROM_TV(self, tval);

    this->m_last_remote_master_timestamp = tval;
    this->m_master_pending_counter = 0;
    this->m_master_sync_pending_counter = 0;
    this->m_sys_handler->write(this->m_sys);

    m_ready.test_and_set(std::memory_order_relaxed);
    m_ready.notify_all();

    this->sendPendingOutboundQueueMessage();
  } else if (m_election_enabled && self->state() == dmn::DMesgStatePb::Ready) {
    assert(!self->masteridentifier().empty());
    assert(0 == this->m_master_pending_counter);

    if (other.identifier() == self->masteridentifier()) {
      if (other.state() == dmn::DMesgStatePb::Ready) {
        this->m_master_sync_pending_counter = 0;
        this->m_last_remote_master_timestamp = tval;
      } else {
        /* other node relinquish its self-proclaim master state
         * so local node also reset the master state
         */
        assert(other.masteridentifier().empty());

        DMESG_PB_SYS_NODE_SET_STATE(self, dmn::DMesgStatePb::MasterPending);
        DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, "");

        DMESG_PB_SYS_NODE_SET_UPDATEDTIMESTAMP_FROM_TV(self, tval);

        this->m_last_remote_master_timestamp = {};
        this->m_master_pending_counter = 0;
        this->m_master_sync_pending_counter = 0;
        this->m_sys_handler->write(this->m_sys);

        m_ready.clear(std::memory_order_relaxed);
      }
    } else if (other.state() == dmn::DMesgStatePb::Ready &&
               other.masteridentifier() != self->masteridentifier()) {
      assert(!self->masteridentifier().empty());
      assert(!other.masteridentifier().empty());

      if (isMoreSenior(other, *self)) {
        // Follow the sender's claimed master when the sender is more senior.

        DMESG_PB_SYS_NODE_SET_MASTERIDENTIFIER(self, other.masteridentifier());
        DMESG_PB_SYS_NODE_SET_UPDATEDTIMESTAMP_FROM_TV(self, tval);

        this->m_last_remote_master_timestamp = tval;
        this->m_master_pending_counter = 0;
        this->m_master_sync_pending_counter = 0;
        this->m_sys_handler->write(this->m_sys);
      }
    }
  } // if (self->state() == dmn::DMesgStatePb::Ready)

  commitMembership(other, decision);
} // method reconciliateDmesgPbSys

auto Dmn_DMesgNet::classifyMembership(const dmn::DMesgSysNodePb &other) const
    -> MembershipDecision {
  if (other.state() == dmn::DMesgStatePb::Destroyed) {
    return MembershipDecision::kDestroyed;
  }

  const auto record{m_membership.find(other.identifier())};
  const auto latest{m_latest_incarnation.find(other.identifier())};
  const bool hasRecord{record != m_membership.end()};
  const bool hasLatest{latest != m_latest_incarnation.end()};
  const auto incarnation{other.incarnation()};
  if (!hasLatest) {
    return MembershipDecision::kJoin;
  }

  if (hasRecord && record->second.m_incarnation == incarnation) {
    return MembershipDecision::kHeartbeat;
  }

  if (!hasRecord && latest->second == incarnation) {
    return MembershipDecision::kRecreate;
  }

  if (!hasRecord || hasSeenPair(other.identifier(), incarnation)) {
    return MembershipDecision::kIgnore;
  }

  return MembershipDecision::kRejoin;
}

void Dmn_DMesgNet::commitMembership(const dmn::DMesgSysNodePb &other,
                                    MembershipDecision decision) {
  if (decision == MembershipDecision::kIgnore) {
    return;
  }

  if (decision == MembershipDecision::kDestroyed) {
    eraseMembership(other.identifier());

    return;
  }

  auto &record{m_membership[other.identifier()]};
  record.m_incarnation = other.incarnation();
  record.m_silent_ticks = 0;
  record.m_suspected = false;
  m_latest_incarnation[other.identifier()] = other.incarnation();
  upsertNodelist(other);
  if (decision != MembershipDecision::kJoin &&
      decision != MembershipDecision::kRejoin) {
    return;
  }

  rememberSeenPair(other.identifier(), other.incarnation());
  if (decision == MembershipDecision::kRejoin) {
    ++m_incarnation_changes;
  }

  if (m_is_master) {
    noteReplayPass();
  } else {
    m_replay_pending = true;
  }
}

void Dmn_DMesgNet::eraseMembership(std::string_view identifier) {
  m_membership.erase(std::string{identifier});
  auto *nodes{m_sys.mutable_body()->mutable_sys()->mutable_nodelist()};
  for (int index{0}; index < nodes->size(); ++index) {
    if (nodes->Get(index).identifier() == identifier) {
      nodes->DeleteSubrange(index, 1);

      return;
    }
  }
}

void Dmn_DMesgNet::upsertNodelist(const dmn::DMesgSysNodePb &other) {
  auto *nodes{m_sys.mutable_body()->mutable_sys()->mutable_nodelist()};
  int index{0};
  while (index < nodes->size() &&
         nodes->Get(index).identifier() != other.identifier()) {
    ++index;
  }

  if (index >= nodes->size()) {
    nodes->Add();
  }

  DMESG_PB_SYS_SET_NODELIST_ELEM_IDENTIFIER(m_sys, index, other.identifier());
  DMESG_PB_SYS_SET_NODELIST_ELEM_MASTERIDENTIFIER(m_sys, index,
                                                  other.masteridentifier());
  DMESG_PB_SYS_SET_NODELIST_ELEM_STATE(m_sys, index, other.state());
  DMESG_PB_SYS_SET_NODELIST_ELEM_INITIALIZEDTIMESTAMP(
      m_sys, index, other.initializedtimestamp());
  DMESG_PB_SYS_SET_NODELIST_ELEM_UPDATEDTIMESTAMP(m_sys, index,
                                                  other.updatedtimestamp());
  nodes->Mutable(index)->set_incarnation(other.incarnation());
}

void Dmn_DMesgNet::advanceMembershipLiveness() {
  if (m_options.m_membership_expiry_ticks == 0 ||
      m_options.m_membership_removal_ticks == 0) {
    return;
  }

  std::vector<std::string> expired;
  for (auto &[identifier, record] : m_membership) {
    ++record.m_silent_ticks;
    if (!record.m_suspected &&
        record.m_silent_ticks >= m_options.m_membership_expiry_ticks) {
      record.m_suspected = true;
      ++m_peers_suspected;
    }

    if (record.m_silent_ticks >= m_options.m_membership_removal_ticks) {
      expired.push_back(identifier);
    }
  }

  for (const auto &identifier : expired) {
    eraseMembership(identifier);
    ++m_peers_expired;
  }
}

void Dmn_DMesgNet::noteReplayPass() {
  ++m_replays_sent;
  if (!m_is_master || !hasOutputHandler()) {
    return;
  }

  // Values accepted before Ready live in the pending queue, not the cache.
  // Publish them first so a deferred master pass replays them too.
  if (m_ready.test(std::memory_order_relaxed)) {
    sendPendingOutboundQueueMessage();
  }

  for (const auto &topicMessage : m_topic_last_dmesgpb) {
    dmn::DMesgPb replay{topicMessage.second};
    DMESG_PB_SET_MSG_PLAYBACK(replay, true);
    DMESG_PB_SET_MSG_FORCE(replay, true);
    DMESG_PB_SET_MSG_SOURCEWRITEHANDLERIDENTIFIER(replay, m_name);

    std::string serialized{};
    replay.SerializeToString(&serialized);
    if (!writeOutput(serialized)) {
      break;
    }
  }
}

auto Dmn_DMesgNet::hasSeenPair(std::string_view identifier,
                               std::uint64_t incarnation) const -> bool {
  for (const auto &pair : m_seen_ledger) {
    if (pair.first == identifier && pair.second == incarnation) {
      return true;
    }
  }

  return false;
}

void Dmn_DMesgNet::rememberSeenPair(const std::string &identifier,
                                    std::uint64_t incarnation) {
  if (hasSeenPair(identifier, incarnation)) {
    return;
  }

  if (m_seen_ledger.size() == s_seenLedgerCapacity) {
    m_seen_ledger.pop_front();
  }

  m_seen_ledger.emplace_back(identifier, incarnation);
}

} // namespace dmn
