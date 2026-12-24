/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibFetch/Fetch/Engine/FetchExecutor.h>
#include <LibWebView/Application.h>
#include <LibWebView/BlobURLStore.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/CookieJar.h>
#include <LibWebView/FileSystemStore.h>
#include <LibWebView/HSTSStore.h>
#include <LibWebView/IndexedDBRegistry.h>
#include <LibWebView/IndexedDBStore.h>
#include <LibWebView/PermissionManager.h>
#include <LibWebView/RequestServerManager.h>
#include <LibWebView/ServiceWorkerCacheStore.h>
#include <LibWebView/ServiceWorkerRegistry.h>
#include <LibWebView/ServiceWorkerStore.h>
#include <LibWebView/StorageJar.h>

namespace WebView {

static u64 s_next_id { 1 };

BrowsingSession::BrowsingSession(IsPrivate is_private)
    : service_worker_registry(make<ServiceWorkerRegistry>(*this))
    , m_id(s_next_id++)
    , m_is_private(is_private)
{
}

bool BrowsingSession::may_start_download() const
{
    // A reset can replace the session before the old windows finish closing.
    return m_is_private == IsPrivate::No || Application::private_session_if_open().ptr() == this;
}

void BrowsingSession::remove_browsing_owner()
{
    VERIFY(m_browsing_owners);
    if (--m_browsing_owners || m_is_private == IsPrivate::No || !Application::is_initialized())
        return;

    m_browsing_has_ended = true;
    Application::the().private_browsing_did_end(*this);
}

BrowsingSession::~BrowsingSession()
{
    if (m_is_private == IsPrivate::Yes && Application::is_initialized()) {
        RequestServerManager::the().retire_session(*this);
        if (!m_browsing_has_ended)
            Application::the().private_browsing_did_end(*this);
    }
    if (m_container.has_value() && Application::is_initialized())
        RequestServerManager::the().retire_session(*this);
    if (fetch_executor)
        fetch_executor->shutdown();
    IndexedDBRegistry::the().remove_session(m_id);
}

NonnullRefPtr<BrowsingSession> BrowsingSession::create(IsPrivate is_private)
{
    auto session = adopt_ref(*new BrowsingSession(is_private));

    if (is_private == IsPrivate::Yes) {
        session->cookie_jar = CookieJar::create();
        session->storage_jar = StorageJar::create();
        session->blob_url_store = make<BlobURLStore>();
        if (auto store = FileSystemStore::create_temporary(); store.is_error())
            warnln("Unable to create a file system store for a private session: {}", store.error());
        else
            session->file_system_store = store.release_value();
        session->hsts_store = HSTSStore::create();
    }

    return session;
}

HTTP::ProxyConfiguration const& BrowsingSession::proxy_configuration() const
{
    if (m_container_settings.proxy.has_value())
        return *m_container_settings.proxy;
    return Application::request_server_options().proxy_configuration;
}

Optional<HTTP::ProxyCredentials> BrowsingSession::proxy_credentials() const
{
    // NB: The proxy would take a container that went by these for the ordinary session.
    if (m_container.has_value())
        return {};
    return Application::request_server_options().proxy_credentials;
}

Vector<String> const& BrowsingSession::preferred_languages() const
{
    if (m_container_settings.preferred_languages.has_value())
        return *m_container_settings.preferred_languages;
    return Application::settings().languages();
}

Optional<StringView> BrowsingSession::time_zone() const
{
    if (m_container_settings.time_zone.has_value())
        return m_container_settings.time_zone->bytes_as_string_view();
    return Application::web_content_options().default_time_zone;
}

NonnullRefPtr<BrowsingSession> BrowsingSession::create_for_container(String container, ContainerSettings settings)
{
    auto session = adopt_ref(*new BrowsingSession(IsPrivate::No));
    session->m_container = move(container);
    session->m_is_temporary_container = settings.is_temporary;
    session->m_container_settings = move(settings);
    return session;
}

}
