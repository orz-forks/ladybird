/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Badge.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/Noncopyable.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibCore/Forward.h>
#include <LibFetch/Fetch/Engine/FetchEngineRecord.h>
#include <LibGC/Function.h>
#include <LibGC/Ptr.h>
#include <LibGC/Root.h>
#include <LibGC/Weak.h>
#include <LibWeb/Export.h>
#include <LibWeb/Forward.h>
#include <LibWebCommon/Fetch/Engine/Ids.h>
#include <LibWebCommon/Fetch/Infrastructure/FetchControllerToken.h>

namespace Web::Fetch::Infrastructure {

// Tracks one agent's controllers by token and roots each started fetch's controller until the fetch ends.
class WEB_API FetchControllerRegistry : public Weakable<FetchControllerRegistry> {
    AK_MAKE_NONCOPYABLE(FetchControllerRegistry);
    AK_MAKE_NONMOVABLE(FetchControllerRegistry);

public:
    FetchControllerRegistry();
    ~FetchControllerRegistry();

    [[nodiscard]] u64 id() const { return m_id; }

    [[nodiscard]] FetchControllerToken add(Badge<FetchController>, FetchController&);
    void remove(Badge<FetchController>, FetchControllerToken);

    [[nodiscard]] GC::Ptr<FetchController> find(FetchControllerToken) const;

    [[nodiscard]] Vector<GC::Root<FetchController>> controllers() const;

    // Keeps the controller of a fetch that has started alive until the fetch is released.
    void root_fetch(Engine::FetchId, GC::Ref<FetchController>);
    // Does nothing for a fetch it does not root.
    void release_fetch(Engine::FetchId);
    [[nodiscard]] bool roots(FetchControllerToken) const;

    // Whether a keepalive fetch has yet to get its response, or to fail. A redirect or a CORS preflight is not the
    // response: this process follows the one and awaits the other before it makes the request itself.
    [[nodiscard]] bool has_unanswered_keepalive_fetch() const;

    // Runs the steps once no keepalive fetch is unanswered, from the event loop. Later steps replace earlier ones.
    void when_keepalive_fetches_are_answered(Function<void()> steps);
    // For the keepalive fetches of a document or worker that is gone. They go on without it, but only for a while, and
    // hold up nothing that comes after it.
    void leave_behind(FetchController&);
    void leave_all_unanswered_keepalive_fetches_behind();
    // For a process that is about to end, whose time the browser limits.
    static void lift_time_limits_of_fetches_left_behind();

    // For a keepalive fetch that starts, gets its response, or ends.
    void keepalive_fetch_did_progress();

    // The same for the agents of all threads. The steps run from the event loop of the thread that hands them in, where
    // an agent that runs on may have started another such fetch by then.
    [[nodiscard]] static bool any_agent_has_unanswered_keepalive_fetch();
    static void when_keepalive_fetches_of_all_agents_are_answered(Function<void()> steps);

private:
    void count_among_agents_with_unanswered_keepalive_fetches(bool);
    void forget_answered_fetches_left_behind();
    void end_left_behind_after(FetchControllerToken, AK::Duration);

    u64 m_id { 0 };
    HashMap<u64, GC::Weak<FetchController>> m_controllers;

    HashMap<Engine::FetchId, GC::Root<FetchController>> m_rooted_fetches;

    Function<void()> m_when_keepalive_fetches_are_answered;
    bool m_is_counted_among_agents_with_unanswered_keepalive_fetches { false };
    HashMap<u64, NonnullRefPtr<Core::Timer>> m_timers_of_fetches_left_behind;
};

}
