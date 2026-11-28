/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibWebView/Application.h>
#include <LibWebView/BlobURLStore.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/CookieJar.h>
#include <LibWebView/HSTSStore.h>
#include <LibWebView/PermissionManager.h>
#include <LibWebView/StorageJar.h>

namespace WebView {

static u64 s_next_id { 1 };

BrowsingSession::BrowsingSession(IsPrivate is_private)
    : m_id(s_next_id++)
    , m_is_private(is_private)
{
}

BrowsingSession::~BrowsingSession() = default;

NonnullRefPtr<BrowsingSession> BrowsingSession::create(IsPrivate is_private)
{
    auto session = adopt_ref(*new BrowsingSession(is_private));

    if (is_private == IsPrivate::Yes) {
        session->cookie_jar = CookieJar::create();
        session->storage_jar = StorageJar::create();
        session->blob_url_store = make<BlobURLStore>();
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
