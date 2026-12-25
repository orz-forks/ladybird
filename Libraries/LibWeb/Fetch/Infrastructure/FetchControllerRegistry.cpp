/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/AnyOf.h>
#include <AK/Atomic.h>
#include <AK/Mutex.h>
#include <AK/NeverDestroyed.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Timer.h>
#include <LibGC/WeakInlines.h>
#include <LibWeb/Fetch/Infrastructure/FetchController.h>
#include <LibWeb/Fetch/Infrastructure/FetchControllerRegistry.h>
#include <LibWeb/HTML/Scripting/Agent.h>

namespace Web::Fetch::Infrastructure {

static Atomic<u64> s_next_registry_id { 1 };
static Atomic<u64> s_next_serial { 1 };

// How long a keepalive fetch may go on once its document or worker is gone. Chromium gives it as long.
static constexpr auto time_of_fetch_left_behind = AK::Duration::from_seconds(30);
// A site can leave such fetches behind with every page, and its server may never respond. So only the last ones get all
// that time. The others get enough for a server that responds.
static constexpr size_t maximum_fetches_left_behind_with_all_time = 12;
static constexpr auto time_of_other_fetches_left_behind = AK::Duration::from_seconds(3);

// What the agents of all threads tell each other.
struct KeepaliveFetchesOfProcess {
    struct LeftBehind {
        FetchControllerToken token;
        MonotonicTime since;
        NonnullRefPtr<Core::WeakEventLoopReference> event_loop;
    };

    Mutex mutex;
    size_t agents_with_unanswered_fetches { 0 };
    RefPtr<Core::WeakEventLoopReference> event_loop_of_waiter;
    Function<void()> when_all_are_answered;
    // In the order they were left behind in.
    Vector<LeftBehind> left_behind;
    bool browser_limits_time { false };
};

static KeepaliveFetchesOfProcess& keepalive_fetches_of_process()
{
    static NeverDestroyed<KeepaliveFetchesOfProcess> fetches;
    return *fetches;
}

FetchControllerRegistry::FetchControllerRegistry()
    : m_id(s_next_registry_id.fetch_add(1))
{
}

FetchControllerRegistry::~FetchControllerRegistry()
{
    count_among_agents_with_unanswered_keepalive_fetches(false);
    auto& fetches = keepalive_fetches_of_process();
    MutexLocker locker(fetches.mutex);
    fetches.left_behind.remove_all_matching([&](auto const& left_behind) { return left_behind.token.registry_id() == m_id; });
}

FetchControllerToken FetchControllerRegistry::add(Badge<FetchController>, FetchController& controller)
{
    FetchControllerToken token { m_id, s_next_serial.fetch_add(1) };
    m_controllers.set(token.serial(), controller);
    return token;
}

void FetchControllerRegistry::remove(Badge<FetchController>, FetchControllerToken token)
{
    VERIFY(token.registry_id() == m_id);
    m_controllers.remove(token.serial());
}

GC::Ptr<FetchController> FetchControllerRegistry::find(FetchControllerToken token) const
{
    VERIFY(token.registry_id() == m_id);
    auto controller = m_controllers.get(token.serial());
    if (!controller.has_value())
        return nullptr;
    return controller->ptr();
}

Vector<GC::Root<FetchController>> FetchControllerRegistry::controllers() const
{
    Vector<GC::Root<FetchController>> controllers;
    controllers.ensure_capacity(m_controllers.size());
    for (auto const& entry : m_controllers) {
        if (auto controller = entry.value.ptr())
            controllers.unchecked_append(GC::make_root(*controller));
    }
    return controllers;
}

void FetchControllerRegistry::root_fetch(Engine::FetchId fetch_id, GC::Ref<FetchController> controller)
{
    auto result = m_rooted_fetches.set(fetch_id, GC::make_root(controller));
    VERIFY(result == HashSetResult::InsertedNewEntry);
}

void FetchControllerRegistry::release_fetch(Engine::FetchId fetch_id)
{
    m_rooted_fetches.remove(fetch_id);
}

bool FetchControllerRegistry::roots(FetchControllerToken token) const
{
    VERIFY(token.registry_id() == m_id);
    for (auto const& [fetch_id, controller] : m_rooted_fetches) {
        if (controller->token() == token)
            return true;
    }
    return false;
}

bool FetchControllerRegistry::has_unanswered_keepalive_fetch() const
{
    return any_of(m_controllers, [](auto const& entry) {
        auto controller = entry.value.ptr();
        return controller && controller->is_keepalive() && controller->is_awaiting_response();
    });
}

void FetchControllerRegistry::leave_behind(FetchController& controller)
{
    VERIFY(controller.is_keepalive() && controller.is_awaiting_response());
    if (m_timers_of_fetches_left_behind.contains(controller.token().serial()))
        return;
    controller.leave_connection_to_others();
    end_left_behind_after(controller.token(), time_of_fetch_left_behind);

    auto& fetches = keepalive_fetches_of_process();
    MutexLocker locker(fetches.mutex);
    auto now = MonotonicTime::now();
    fetches.left_behind.append({ controller.token(), now, Core::EventLoop::current_weak() });
    if (fetches.left_behind.size() <= maximum_fetches_left_behind_with_all_time)
        return;
    auto const& other = fetches.left_behind[fetches.left_behind.size() - maximum_fetches_left_behind_with_all_time - 1];
    auto time_left = max(AK::Duration::zero(), time_of_other_fetches_left_behind - (now - other.since));
    other.event_loop->deferred_invoke([token = other.token, time_left] {
        // NB: The agent of the thread is the one that left the fetch behind, or a later one of the same thread.
        auto& registry = HTML::surrounding_agent().fetch_controller_registry;
        if (registry.id() == token.registry_id())
            registry.end_left_behind_after(token, time_left);
    });
}

void FetchControllerRegistry::leave_all_unanswered_keepalive_fetches_behind()
{
    for (auto& controller : controllers()) {
        if (controller->is_keepalive() && controller->is_awaiting_response())
            leave_behind(*controller);
    }
}

void FetchControllerRegistry::end_left_behind_after(FetchControllerToken token, AK::Duration time)
{
    if (auto timer = m_timers_of_fetches_left_behind.take(token.serial()); timer.has_value())
        (*timer)->stop();
    auto controller = find(token);
    if (!controller || !controller->is_awaiting_response())
        return;
    auto timer = Core::Timer::create_single_shot(time, [this, token] {
        {
            auto& fetches = keepalive_fetches_of_process();
            MutexLocker locker(fetches.mutex);
            if (fetches.browser_limits_time)
                return;
        }
        if (auto controller = find(token); controller && controller->is_awaiting_response())
            controller->stop_fetch();
    });
    timer->start();
    m_timers_of_fetches_left_behind.set(token.serial(), move(timer));
}

void FetchControllerRegistry::forget_answered_fetches_left_behind()
{
    if (m_timers_of_fetches_left_behind.is_empty())
        return;
    auto is_answered = [&](FetchControllerToken token) {
        auto controller = find(token);
        return !controller || !controller->is_awaiting_response();
    };
    auto& fetches = keepalive_fetches_of_process();
    MutexLocker locker(fetches.mutex);
    fetches.left_behind.remove_all_matching([&](auto const& left_behind) {
        if (left_behind.token.registry_id() != m_id || !is_answered(left_behind.token))
            return false;
        // NB: The timer of the fetch may be what ended it.
        if (auto timer = m_timers_of_fetches_left_behind.take(left_behind.token.serial()); timer.has_value()) {
            (*timer)->stop();
            Core::deferred_invoke([timer = timer.release_value()] { });
        }
        return true;
    });
}

void FetchControllerRegistry::lift_time_limits_of_fetches_left_behind()
{
    auto& fetches = keepalive_fetches_of_process();
    MutexLocker locker(fetches.mutex);
    fetches.browser_limits_time = true;
}

void FetchControllerRegistry::when_keepalive_fetches_are_answered(Function<void()> steps)
{
    m_when_keepalive_fetches_are_answered = move(steps);
    keepalive_fetch_did_progress();
}

void FetchControllerRegistry::keepalive_fetch_did_progress()
{
    auto has_unanswered = has_unanswered_keepalive_fetch();
    count_among_agents_with_unanswered_keepalive_fetches(has_unanswered);
    forget_answered_fetches_left_behind();
    if (has_unanswered || !m_when_keepalive_fetches_are_answered)
        return;
    Core::deferred_invoke(exchange(m_when_keepalive_fetches_are_answered, {}));
}

void FetchControllerRegistry::count_among_agents_with_unanswered_keepalive_fetches(bool has_unanswered)
{
    if (exchange(m_is_counted_among_agents_with_unanswered_keepalive_fetches, has_unanswered) == has_unanswered)
        return;
    auto& fetches = keepalive_fetches_of_process();
    MutexLocker locker(fetches.mutex);
    if (has_unanswered) {
        ++fetches.agents_with_unanswered_fetches;
        return;
    }
    --fetches.agents_with_unanswered_fetches;
    if (fetches.agents_with_unanswered_fetches == 0 && fetches.when_all_are_answered)
        fetches.event_loop_of_waiter->deferred_invoke(exchange(fetches.when_all_are_answered, {}));
}

bool FetchControllerRegistry::any_agent_has_unanswered_keepalive_fetch()
{
    auto& fetches = keepalive_fetches_of_process();
    MutexLocker locker(fetches.mutex);
    return fetches.agents_with_unanswered_fetches > 0;
}

void FetchControllerRegistry::when_keepalive_fetches_of_all_agents_are_answered(Function<void()> steps)
{
    auto& fetches = keepalive_fetches_of_process();
    MutexLocker locker(fetches.mutex);
    if (fetches.agents_with_unanswered_fetches == 0) {
        Core::deferred_invoke(move(steps));
        return;
    }
    fetches.event_loop_of_waiter = Core::EventLoop::current_weak();
    fetches.when_all_are_answered = move(steps);
}

}
