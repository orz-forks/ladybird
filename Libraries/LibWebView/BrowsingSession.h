/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Badge.h>
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/HashMap.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/RefCounted.h>
#include <AK/RefPtr.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <LibRequests/CertificateError.h>
#include <LibWebView/AuthenticationStore.h>
#include <LibWebView/Export.h>
#include <LibWebView/Forward.h>
#include <LibWebView/SessionSettings.h>

namespace Web::Fetch::Engine {

class FetchExecutor;

}

namespace WebView {

enum class IsPrivate : u8 {
    No,
    Yes,
};

// A private session stops accepting new views when its last view and content process go away.
// Downloads already in progress may still need its RequestServers and cookies to finish.
// A container's session ends once its last view, content process and download are gone.
class WEBVIEW_API BrowsingSession
    : public RefCounted<BrowsingSession>
    , public Weakable<BrowsingSession> {
public:
    static NonnullRefPtr<BrowsingSession> create(IsPrivate);
    // NB: The application fills in what the container keeps its site data in.
    static NonnullRefPtr<BrowsingSession> create_for_container(String container, SessionSettings);
    ~BrowsingSession();

    // A container's session is not private: its history, downloads and crash reports are kept as those of the
    // ordinary session are. Only its site data is its own.
    IsPrivate is_private() const { return m_is_private; }

    void add_browsing_owner() { ++m_browsing_owners; }
    void remove_browsing_owner();
    bool may_start_download() const;
    bool browsing_has_ended() const { return m_browsing_has_ended; }

    // No two sessions of the application share an ID.
    u64 id() const { return m_id; }

    // The container whose site data the session holds, if any.
    Optional<String> const& container() const { return m_container; }
    // The settings of the session as they are now: its container's, or else those of the ordinary session, which the
    // application updates while the session lives.
    // NB: A container takes nothing from the ordinary session. The proxy on the proxy socket would take one that went by
    //     the credentials of the ordinary session for that session.
    SessionSettings const& settings() const;
    void set_container_settings(Badge<Application>, SessionSettings settings) { m_container_settings = move(settings); }
    // Whether the container was temporary when the session began, so that it keeps nothing on disk. A change to the
    // container's settings only applies to its next session.
    bool is_temporary_container() const { return m_is_temporary_container; }

    // What the session uses: what its settings say, or else the browser's.
    HTTP::ProxyConfiguration const& proxy_configuration() const;
    // Nothing: requests of the session fail when there is a proxy socket.
    Optional<HTTP::ProxyCredentials> const& proxy_credentials() const { return settings().proxy_credentials; }
    bool http2_enabled() const { return settings().http2; }
    Vector<String> const& preferred_languages() const;
    Optional<StringView> time_zone() const;
    // A container with a proxy of its own leaves the browser's proxy auto-config script to the others.
    bool uses_browser_proxy_autoconfig() const { return !settings().proxy.has_value(); }
    // Names the cache directories of the container's sites, besides the key of the ordinary session's. Empty for a
    // session that keeps no disk cache of its own.
    ByteBuffer container_cache_key;

    // NB: Null for the ordinary session until Application fills these in during startup.
    OwnPtr<CookieJar> cookie_jar;
    OwnPtr<StorageJar> storage_jar;
    OwnPtr<IndexedDBStore> indexed_db_store;
    OwnPtr<BlobURLStore> blob_url_store;
    // NB: Null if the store could not be created, which leaves the session without an origin private file system.
    OwnPtr<FileSystemStore> file_system_store;
    OwnPtr<HSTSStore> hsts_store;
    AuthenticationStore authentication_store;
    OwnPtr<ServiceWorkerStore> service_worker_store;
    OwnPtr<ServiceWorkerCacheStore> service_worker_cache_store;
    OwnPtr<PermissionManager> permission_manager;
    RefPtr<Web::Fetch::Engine::FetchExecutor> fetch_executor;

    struct CertificateException {
        ByteString host;
        u16 port { 0 };
        ByteString fingerprint;
        // Trust covers only the errors the user reviewed.
        Requests::CertificateError errors { Requests::CertificateError::None };
        // RequestServer's description of unnamed errors.
        ByteString error_details;

        bool operator==(CertificateException const&) const = default;
    };

    // Keep recent rejections until their warnings arrive, so users can only trust certificates actually presented.
    struct RejectedCertificate {
        CertificateException certificate;
        MonotonicTime rejected_at;
    };
    HashMap<ByteString, Vector<RejectedCertificate>> rejected_certificates;

    // Every RequestServer of the session accepts these, including those launched after the user trusted them.
    Vector<CertificateException> trusted_certificates;
    NonnullOwnPtr<ServiceWorkerRegistry> service_worker_registry;

private:
    explicit BrowsingSession(IsPrivate);

    size_t m_browsing_owners { 0 };
    bool m_browsing_has_ended { false };
    u64 m_id { 0 };
    IsPrivate m_is_private { IsPrivate::No };
    Optional<String> m_container;
    SessionSettings m_container_settings;
    bool m_is_temporary_container { false };
};

}
