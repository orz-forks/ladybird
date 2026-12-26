/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "HeadlessTest.h"
#include "PageServer.h"
#include <LibIPC/ChannelEnd.h>
#include <LibIPC/Transport.h>
#include <LibTest/TestCase.h>
#include <LibWebView/CanonicalDocument.h>
#include <LibWebView/CanonicalEnvironmentSettingsObject.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/CanonicalWindow.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/WebContentClient.h>
#include <LibWebView/WebContentPage.h>
#include <LibWebView/WebWorkerClient.h>
#include <LibWebView/WorkerAgentManager.h>
#include <WebContent/WebWorkerClientEndpoint.h>
#include <WebContent/WebWorkerServerEndpoint.h>

// A worker asks which service worker is to handle the fetch of its script, and names its environment as it does. The
// Hub can have forgotten that environment by then, as when the last owner of a shared worker goes while the script
// loads. The worker's process has done nothing wrong, unless what the worker names was never its own.

namespace {

struct Worker {
    NonnullRefPtr<WebView::WebWorkerClient> client;
    Web::HTML::WorkerAgentId agent_id { 0 };
    Web::HTML::WorkerAgentOwnerToken owner_token { 0 };
    Web::HTML::EnvironmentId environment_id;
    // The worker's end of its connection, which nothing in the page's process takes up.
    IPC::ChannelEnd<WebWorkerServerEndpoint> end;
};

class Browser {
public:
    Browser()
    {
        m_view->on_web_content_crashed = [](auto) { };
        m_view->on_title_change = [&](Utf16String const& title) { m_title = title; };
        m_view->load_from_browser_ui(m_server.url("localhost"sv, "/"sv));
        VERIFY(Test::spin_until([&] { return m_title == "loaded"sv; }));
        m_view->on_title_change = nullptr;
    }

    WebView::WebContentPage& page() { return m_view->page(); }
    URL::URL script_url() const { return m_server.url("localhost"sv, "/worker.js"sv); }

    Web::HTML::EnvironmentId environment_of_page() const
    {
        return m_view->traversable().active_document().relevant_global_object().relevant_settings_object().id();
    }

    Worker start_shared_worker(StringView name)
    {
        Web::HTML::WorkerAgentStartRequest request {
            .url = script_url(),
            .agent_type = Web::HTML::AgentType::SharedWorker,
            .type = Web::HTML::WorkerType::Classic,
            .credentials = Web::HTML::RequestCredentials::SameOrigin,
            .name = MUST(String::from_utf8(name)),
            .extended_lifetime = false,
            .outside_port = Web::HTML::TransferDataEncoder {},
            .outside_settings = settings_of_page(),
            .owner_token = ++m_last_owner_token,
        };
        auto owner_token = request.owner_token;
        auto started = static_cast<WebContentClientStub&>(page().client()).start_worker_agent(page().id(), move(request));
        VERIFY(started.agent_id() != 0);

        Optional<Worker> worker;
        WebView::WorkerAgentManager::the().for_each_agent_environment([&](WebView::WebWorkerClient& client, auto const& settings, auto const*, auto) {
            if (client.agent_id() == started.agent_id())
                worker = Worker { client, client.agent_id(), owner_token, settings.id(), started.take_worker_end().release_value() };
        });
        return worker.release_value();
    }

    void close(Worker const& worker)
    {
        static_cast<WebContentClientStub&>(page().client()).close_worker_agent(page().id(), worker.agent_id, worker.owner_token);
        VERIFY(!worker.client->inside_settings());
        VERIFY(worker.client->is_open());
    }

    void ask_for_a_match(Worker const& worker, Web::HTML::EnvironmentId const& reserved_client)
    {
        auto request = make<Messages::WebWorkerClient::DidRequestServiceWorkerMatch>(reserved_client, script_url());
        VERIFY(!MUST(static_cast<WebWorkerClientStub&>(*worker.client).handle(move(request))));
    }

private:
    Web::HTML::HostedEnvironmentSettings settings_of_page() const
    {
        return {
            .id = environment_of_page(),
            .api_base_url = script_url(),
            .policy_container = {},
            .cross_origin_isolated_capability = Web::HTML::CanUseCrossOriginIsolatedAPIs::No,
            .agent_cluster_id = {},
            .time_origin = 0,
            .global = Web::HTML::HostedEnvironmentSettings::Window { .document_url = script_url() },
        };
    }

    Test::PageServer m_server { [](StringView) -> Test::PageResponse { return { .body = "<!DOCTYPE html><title>loaded</title>"sv }; } };
    NonnullOwnPtr<WebView::HeadlessWebView> m_view { Test::create_view() };
    Utf16String m_title;
    Web::HTML::WorkerAgentOwnerToken m_last_owner_token { 1000 };
};

}

TEST_CASE(a_worker_may_name_its_environment_after_the_hub_forgot_it)
{
    Test::HeadlessTestEnvironment environment { "TestRendererWorkerClaims"sv };
    auto app = TRY_OR_FAIL(environment.create_application());
    Browser browser;

    auto worker = browser.start_shared_worker("closing"sv);
    browser.ask_for_a_match(worker, worker.environment_id);
    EXPECT(browser.page().client().is_open());

    browser.close(worker);
    browser.ask_for_a_match(worker, worker.environment_id);
    EXPECT(browser.page().client().is_open());
    EXPECT(worker.client->is_open());
}

TEST_CASE(a_worker_that_names_another_environment_loses_its_process)
{
    Test::HeadlessTestEnvironment environment { "TestRendererWorkerClaims"sv };
    auto app = TRY_OR_FAIL(environment.create_application());

    enum class WorkerIs {
        Running,
        Closing,
    };
    enum class Names {
        ThePage,
        ARunningWorker,
        AClosingWorker,
        Nothing,
    };
    for (auto worker_is : { WorkerIs::Running, WorkerIs::Closing }) {
        for (auto names : { Names::ThePage, Names::ARunningWorker, Names::AClosingWorker, Names::Nothing }) {
            Browser browser;
            auto worker = browser.start_shared_worker("claiming"sv);
            auto other_worker = browser.start_shared_worker("claimed"sv);
            if (worker_is == WorkerIs::Closing)
                browser.close(worker);
            if (names == Names::AClosingWorker)
                browser.close(other_worker);

            auto claimed = [&] {
                switch (names) {
                case Names::ThePage:
                    return browser.environment_of_page();
                case Names::ARunningWorker:
                case Names::AClosingWorker:
                    return other_worker.environment_id;
                case Names::Nothing:
                    return Web::HTML::EnvironmentId::generate();
                }
                VERIFY_NOT_REACHED();
            }();
            NonnullRefPtr client = browser.page().client();
            VERIFY(client->is_open());
            browser.ask_for_a_match(worker, claimed);
            EXPECT(!client->is_open());
            EXPECT(!worker.client->is_open());
        }
    }
}
