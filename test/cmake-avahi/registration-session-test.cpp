/**
 * Copyright © 2026 Chee Bin HOH. All rights reserved.
 *
 * @file registration-session-test.cpp
 * @brief Controlled native registration/session integration tests.
 */

#include "dmn-discovery-avahi-registration-session.hpp"

#include <avahi-common/error.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

struct AvahiSimplePoll {};
struct AvahiClient {};
struct AvahiEntryGroup {
  AvahiEntryGroupCallback m_callback;
  void *m_context;
};

namespace {
using namespace dmn::detail;
using namespace std::chrono_literals;

void check(bool value, const char *message) {
  if (!value) {
    throw std::runtime_error{message};
  }
}

template <typename Predicate> void waitFor(Predicate predicate) {
  const auto deadline{std::chrono::steady_clock::now() + 4s};
  while (!predicate() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }

  check(predicate(), "timed out waiting for registration state");
}

class Poll final : public DiscoveryAvahiApi {
public:
  AvahiSimplePoll *newPoll() override { return &m_poll; }

  void freePoll(AvahiSimplePoll *) noexcept override { ++m_polls_freed; }

  const AvahiPoll *pollApi(AvahiSimplePoll *) override { return &m_api; }

  int iterate(AvahiSimplePoll *, int timeout) override {
    std::unique_lock lock{m_mutex};
    if (timeout < 0) {
      m_changed.wait(lock, [&] { return m_woken || m_event; });
    } else if (timeout > 0) {
      m_changed.wait_for(lock, std::chrono::milliseconds{timeout},
                         [&] { return m_woken || m_event; });
    }

    m_woken = false;
    auto event{std::move(m_event)};
    m_event = {};
    lock.unlock();
    if (event) {
      event();
    }

    return m_fail_iteration ? -1 : 0;
  }

  void wake(AvahiSimplePoll *) noexcept override {
    std::lock_guard lock{m_mutex};
    m_woken = true;
    m_changed.notify_one();
  }

  AvahiClient *newClient(const AvahiPoll *, AvahiClientCallback callback,
                         void *context, int *) override {
    m_callback = callback;
    m_context = context;
    ++m_clients_created;
    callback(&m_client,
             m_initially_running ? AVAHI_CLIENT_S_RUNNING
                                 : AVAHI_CLIENT_CONNECTING,
             context);

    return &m_client;
  }

  void freeClient(AvahiClient *) noexcept override { ++m_clients_freed; }

  int clientError(AvahiClient *) override { return AVAHI_ERR_DISCONNECTED; }

  const char *errorString(int) override { return "disconnected"; }

  void post(std::function<void()> event) {
    std::lock_guard lock{m_mutex};
    check(!m_event, "only one pending fake event supported");
    m_event = std::move(event);
    m_changed.notify_one();
  }

  void disconnect() {
    post([this] { m_callback(&m_client, AVAHI_CLIENT_FAILURE, m_context); });
  }

  void disconnectNow() {
    m_callback(&m_client, AVAHI_CLIENT_FAILURE, m_context);
  }

  void running() {
    post([this] { m_callback(&m_client, AVAHI_CLIENT_S_RUNNING, m_context); });
  }

  void failIteration() {
    post([this] { m_fail_iteration = true; });
  }

  bool m_initially_running{true};
  std::atomic<int> m_clients_created{0}, m_clients_freed{0}, m_polls_freed{0};

private:
  AvahiSimplePoll m_poll{};
  AvahiClient m_client{};
  AvahiPoll m_api{};
  std::mutex m_mutex;
  std::condition_variable m_changed;
  bool m_woken{false};
  bool m_fail_iteration{false};
  std::function<void()> m_event;
  AvahiClientCallback m_callback{nullptr};
  void *m_context{nullptr};
};

class Groups final : public DiscoveryAvahiRegistrationApi {
public:
  AvahiEntryGroup *create(AvahiClient *, AvahiEntryGroupCallback callback,
                          void *context) override {
    if (m_fail_create_allocation) {
      throw std::bad_alloc{};
    }

    if (m_created++ == 0) {
      m_worker = std::this_thread::get_id();
    }

    check(m_worker == std::this_thread::get_id(), "create off worker");
    auto *group{new AvahiEntryGroup{callback, context}};
    m_current = group;
    m_in_create = true;
    if (m_during_create) {
      m_during_create();
    }

    callback(group, AVAHI_ENTRY_GROUP_UNCOMMITED, context);
    m_in_create = false;

    return group;
  }

  void free(AvahiEntryGroup *group) noexcept override {
    if (m_worker != std::this_thread::get_id() || m_in_callback ||
        m_in_create) {
      m_wrong_free = true;
    }

    if (m_current == group) {
      m_current = nullptr;
    }

    ++m_freed;
    delete group;
  }

  int add(AvahiEntryGroup *, AvahiIfIndex, AvahiProtocol, AvahiPublishFlags,
          const char *, const char *, const char *, std::uint16_t,
          AvahiStringList *) override {
    return 0;
  }

  int commit(AvahiEntryGroup *group) override {
    if (m_commit_result != 0) {
      return m_commit_result;
    }

    emit(group, AVAHI_ENTRY_GROUP_ESTABLISHED);

    return 0;
  }

  int clientError(AvahiClient *) override { return AVAHI_ERR_FAILURE; }

  const char *errorString(int) override { return "fake failure"; }

  void emit(AvahiEntryGroup *group, AvahiEntryGroupState state) {
    m_in_callback = true;
    group->m_callback(group, state, group->m_context);
    m_in_callback = false;
  }

  std::atomic<int> m_created{0}, m_freed{0};
  int m_commit_result{0};
  bool m_fail_create_allocation{false};
  std::function<void()> m_during_create;
  std::atomic<bool> m_wrong_free{false};
  AvahiEntryGroup *m_current{nullptr}; // Accessed only by the worker.

private:
  std::thread::id m_worker;
  bool m_in_callback{false};
  bool m_in_create{false};
};

DiscoveryAdvertisement advertisement() {
  return {{"Printer", "_ipp._tcp", "local.", 7}, 8080, {{'a'}}};
}

void lifecycle() {
  auto poll{std::make_shared<Poll>()};
  auto groups{std::make_shared<Groups>()};
  auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
  check(client.has_value(), "client creation failed");
  auto registration{(*client)->advertise(advertisement(), {})};
  check(registration.has_value(), "registration admission failed");
  check(registration->status().m_state ==
            DiscoveryRegistrationState::kEstablished,
        "synchronous establishment lost");
  check(groups->m_created == 1, "entry group not created");

  poll->disconnect();
  waitFor([&] {
    return registration->status().m_state ==
           DiscoveryRegistrationState::kUnavailable;
  });
  waitFor([&] { return groups->m_freed == 1 && poll->m_clients_freed == 1; });
  waitFor([&] {
    return groups->m_created == 2 &&
           registration->status().m_state ==
               DiscoveryRegistrationState::kEstablished;
  });

  poll->post([groups] {
    groups->emit(groups->m_current, AVAHI_ENTRY_GROUP_COLLISION);
  });
  waitFor([&] {
    return registration->status().m_state ==
           DiscoveryRegistrationState::kCollision;
  });
  waitFor([&] { return groups->m_freed == 2; });
  check(registration->stop().has_value(), "registration stop failed");
  check(registration->stop().has_value(), "repeated stop failed");
  check((*client)->shutdown().has_value(), "shutdown failed");
  check(!groups->m_wrong_free && poll->m_polls_freed == 1,
        "incorrect worker or callback cleanup");
}

void stopOwnsOnlyOne() {
  auto poll{std::make_shared<Poll>()};
  auto groups{std::make_shared<Groups>()};
  auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
  check(client.has_value(), "client creation failed");
  auto first{(*client)->advertise(advertisement(), {})};
  auto second{(*client)->advertise(advertisement(), {})};
  check(first && second, "two registrations not accepted");
  check(first->stop().has_value(), "first stop failed");
  check(groups->m_freed == 1 && second->nativeActive(),
        "first stop affected second registration");
  check((*client)->shutdown().has_value(), "shutdown failed");
  check(groups->m_freed == 2 && !groups->m_wrong_free,
        "shutdown did not release second registration");
}

void offlineAdmissionAndPreflight() {
  auto poll{std::make_shared<Poll>()};
  poll->m_initially_running = false;
  auto groups{std::make_shared<Groups>()};
  auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
  check(client.has_value(), "client creation failed");
  auto invalid{advertisement()};
  invalid.m_txt.push_back({});
  auto rejected{(*client)->advertise(std::move(invalid), {})};
  check(!rejected &&
            rejected.error().m_kind == DiscoveryErrorKind::kUnsupported,
        "unsupported advertisement accepted offline");
  auto kept{(*client)->advertise(advertisement(), {})};
  auto stopped{(*client)->advertise(advertisement(), {})};
  check(kept && stopped &&
            kept->status().m_state == DiscoveryRegistrationState::kUnavailable,
        "offline admission failed");
  check(stopped->stop().has_value(), "offline stop failed");
  poll->running();
  waitFor([&] {
    return kept->status().m_state == DiscoveryRegistrationState::kEstablished;
  });
  check(groups->m_created == 1, "recovery restarted stopped registration");
  check((*client)->shutdown().has_value(), "shutdown failed");
}

void daemonLossDoesNotReviveTerminalRegistration() {
  for (const auto &[commitResult, terminal] :
       {std::pair{AVAHI_ERR_COLLISION, DiscoveryRegistrationState::kCollision},
        std::pair{AVAHI_ERR_FAILURE, DiscoveryRegistrationState::kFailed}}) {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    groups->m_commit_result = commitResult;
    auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration && registration->status().m_state == terminal,
          "terminal registration state missing");
    poll->disconnect();
    waitFor([&] { return poll->m_clients_created >= 2; });
    auto barrier{(*client)->advertise(advertisement(), {})};
    check(barrier.has_value(), "registration barrier failed");
    check(registration->status().m_state == terminal,
          "daemon loss revived terminal registration");
    check(groups->m_created == 2, "recovery restarted terminal registration");
    check((*client)->shutdown().has_value(), "shutdown failed");
  }
}

void pollFailureDoesNotOverwriteTerminalRegistration() {
  for (const auto &[commitResult, terminal] :
       {std::pair{AVAHI_ERR_COLLISION, DiscoveryRegistrationState::kCollision},
        std::pair{AVAHI_ERR_FAILURE, DiscoveryRegistrationState::kFailed}}) {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    groups->m_commit_result = commitResult;
    auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration && registration->status().m_state == terminal,
          "terminal registration state missing");
    const auto error{registration->status().m_error};
    poll->failIteration();
    waitFor([&] { return poll->m_polls_freed == 1; });
    const auto status{registration->status()};
    check(status.m_state == terminal && status.m_error && error &&
              status.m_error->m_message == error->m_message,
          "poll failure overwrote terminal registration");
    check(!(*client)->shutdown(), "fatal poll failure reported as success");
  }
}

void nativeFailuresAndOverflow() {
  {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    groups->m_fail_create_allocation = true;
    auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration &&
              registration->status().m_state ==
                  DiscoveryRegistrationState::kFailed &&
              registration->status().m_error &&
              registration->status().m_error->m_kind ==
                  DiscoveryErrorKind::kResourceLimit,
          "native allocation failure hidden");
    check(!registration->nativeActive(), "failed native work remained active");
    check((*client)->shutdown().has_value(), "shutdown failed");
  }

  {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    groups->m_commit_result = AVAHI_ERR_COLLISION;
    auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration && registration->status().m_state ==
                              DiscoveryRegistrationState::kCollision,
          "immediate collision hidden");
    check(groups->m_freed == 1 && !groups->m_wrong_free,
          "immediate collision cleanup failed");
    check((*client)->shutdown().has_value(), "shutdown failed");
  }

  {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    groups->m_commit_result = AVAHI_ERR_FAILURE;
    auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration && registration->status().m_state ==
                              DiscoveryRegistrationState::kFailed,
          "commit failure hidden");
    check(groups->m_freed == 1, "failed commit leaked group");
    check((*client)->shutdown().has_value(), "shutdown failed");
  }

  {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration.has_value(), "registration admission failed");
    poll->post([groups] {
      groups->emit(groups->m_current, AVAHI_ENTRY_GROUP_FAILURE);
    });
    waitFor([&] {
      return registration->status().m_state ==
             DiscoveryRegistrationState::kFailed;
    });
    waitFor([&] { return groups->m_freed == 1; });
    check(!groups->m_wrong_free, "failure freed group in callback");
    check((*client)->shutdown().has_value(), "shutdown failed");
  }

  {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    std::atomic<int> transitions{0};
    auto client{DiscoveryAvahiRegistrationSessions::create(
        {}, poll, groups, std::chrono::steady_clock::now,
        [&](DiscoveryRegistrationFaultPoint point) {
          if (point == DiscoveryRegistrationFaultPoint::kTransitionDelivery &&
              ++transitions == 2) {
            throw std::bad_alloc{};
          }
        })};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration && registration->status().m_state ==
                              DiscoveryRegistrationState::kOverflow,
          "delivery overflow hidden");
    check(groups->m_freed == 1 && !groups->m_wrong_free,
          "overflow did not safely withdraw group");
    check((*client)->shutdown().has_value(), "shutdown failed");
  }
}

void destructionWithdraws() {
  auto poll{std::make_shared<Poll>()};
  auto groups{std::make_shared<Groups>()};
  DiscoveryRegistrationHandle registration;
  {
    auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
    check(client.has_value(), "client creation failed");
    auto accepted{(*client)->advertise(advertisement(), {})};
    check(accepted.has_value(), "registration admission failed");
    registration = *accepted;
  }

  check(groups->m_freed == 1 && poll->m_clients_freed == 1 &&
            !groups->m_wrong_free,
        "destruction did not release group before client");
  check(registration.status().m_state == DiscoveryRegistrationState::kStopped,
        "status not retained after destruction");
}

void nestedClientLossDuringCreate() {
  auto poll{std::make_shared<Poll>()};
  auto groups{std::make_shared<Groups>()};
  groups->m_during_create = [poll] { poll->disconnectNow(); };
  auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
  check(client.has_value(), "client creation failed");
  auto registration{(*client)->advertise(advertisement(), {})};
  check(registration && registration->status().m_state ==
                            DiscoveryRegistrationState::kUnavailable,
        "nested disconnect not applied");
  check(groups->m_freed == 1 && !groups->m_wrong_free,
        "nested disconnect freed group during native creation");
  check((*client)->shutdown().has_value(), "shutdown failed");
}

void fatalBackendFailures() {
  for (const bool callbackFailure : {false, true}) {
    auto poll{std::make_shared<Poll>()};
    auto groups{std::make_shared<Groups>()};
    std::atomic<bool> inject{false};
    auto client{DiscoveryAvahiRegistrationSessions::create(
        {}, poll, groups, std::chrono::steady_clock::now,
        [&](DiscoveryRegistrationFaultPoint point) {
          if (point == DiscoveryRegistrationFaultPoint::kTransitionDelivery &&
              inject.exchange(false)) {
            throw std::runtime_error{"injected transition failure"};
          }
        })};
    check(client.has_value(), "client creation failed");
    auto registration{(*client)->advertise(advertisement(), {})};
    check(registration.has_value(), "registration admission failed");
    if (callbackFailure) {
      inject = true;
      poll->disconnect();
    } else {
      poll->failIteration();
    }

    waitFor([&] {
      return registration->status().m_state ==
             DiscoveryRegistrationState::kFailed;
    });
    waitFor([&] { return poll->m_clients_freed == 1; });
    check(groups->m_freed == 1 && !groups->m_wrong_free,
          "fatal failure did not withdraw native group");
    check(registration->status().m_error.has_value(),
          "fatal failure detail missing");
    check(!(*client)->shutdown(), "fatal poll failure reported as success");
  }
}

void initialCallbackFailureKeepsAcceptedHandle() {
  auto poll{std::make_shared<Poll>()};
  auto groups{std::make_shared<Groups>()};
  DiscoveryOptions options{};
  options.m_max_registrations = 1;
  auto client{
      DiscoveryAvahiRegistrationSessions::create(options, poll, groups)};
  check(client.has_value(), "client creation failed");
  auto registration{(*client)->advertise(
      advertisement(), [](DiscoveryRegistrationStatus status) {
        if (status.m_state == DiscoveryRegistrationState::kUnavailable) {
          throw std::runtime_error{"initial callback failed"};
        }
      })};
  check(registration.has_value(), "accepted handle was orphaned");
  waitFor([&] { return registration->status().m_error.has_value(); });
  check(registration->stop().has_value(), "accepted handle cleanup failed");
  auto retry{(*client)->advertise(advertisement(), {})};
  check(retry.has_value(), "failed admission retained registration capacity");
  check((*client)->shutdown().has_value(), "shutdown failed");
}

void stopDrainsCallback() {
  auto poll{std::make_shared<Poll>()};
  auto groups{std::make_shared<Groups>()};
  auto client{DiscoveryAvahiRegistrationSessions::create({}, poll, groups)};
  check(client.has_value(), "client creation failed");
  std::promise<void> entered;
  std::promise<void> release;
  auto released{release.get_future().share()};
  auto registration{(*client)->advertise(
      advertisement(), [&](DiscoveryRegistrationStatus status) {
        if (status.m_state == DiscoveryRegistrationState::kEstablished) {
          entered.set_value();
          released.wait();
        }
      })};
  check(registration.has_value(), "registration admission failed");
  check(entered.get_future().wait_for(2s) == std::future_status::ready,
        "callback did not start");
  auto stopped{
      std::async(std::launch::async, [&] { return registration->stop(); })};
  waitFor([&] { return groups->m_freed == 1; });
  check(stopped.wait_for(10ms) == std::future_status::timeout,
        "stop returned before callback drained");
  release.set_value();
  check(stopped.get().has_value(), "stop failed");
  check((*client)->shutdown().has_value(), "shutdown failed");
}

void callbackFailureFallback() {
  auto poll{std::make_shared<Poll>()};
  auto groups{std::make_shared<Groups>()};
  auto client{DiscoveryAvahiRegistrationSessions::create(
      {}, poll, groups, std::chrono::steady_clock::now,
      [](DiscoveryRegistrationFaultPoint point) {
        if (point == DiscoveryRegistrationFaultPoint::kCallbackCleanup) {
          throw std::bad_alloc{};
        }
      })};
  check(client.has_value(), "client creation failed");
  auto registration{(*client)->advertise(
      advertisement(), [](DiscoveryRegistrationStatus status) {
        if (status.m_state == DiscoveryRegistrationState::kEstablished) {
          throw std::runtime_error{"callback failed"};
        }
      })};
  check(registration.has_value(), "registration admission failed");
  waitFor([&] {
    return registration->status().m_state ==
           DiscoveryRegistrationState::kStopped;
  });
  waitFor([&] { return groups->m_freed == 1; });
  check(!groups->m_wrong_free, "callback failure cleanup was not worker-owned");
  check(registration->stop().has_value(), "callback failure stop failed");
  check((*client)->shutdown().has_value(), "shutdown failed");
}
} // namespace

int main() {
  lifecycle();
  stopOwnsOnlyOne();
  offlineAdmissionAndPreflight();
  daemonLossDoesNotReviveTerminalRegistration();
  pollFailureDoesNotOverwriteTerminalRegistration();
  nativeFailuresAndOverflow();
  callbackFailureFallback();
  stopDrainsCallback();
  destructionWithdraws();
  nestedClientLossDuringCreate();
  fatalBackendFailures();
  initialCallbackFailureKeepsAcceptedHandle();
}
