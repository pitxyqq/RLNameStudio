#pragma once

#include "cert_manager.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <winsock2.h>
#include <openssl/types.h>

// 8080 is avoided: local tools (Steam helpers and others) run their own servers there and
// would otherwise send their traffic into this proxy.
// The listener prefers kDefaultProxyPort and walks up to kProxyPortAttempts ports when
// another program already owns it. ProxyServer::port() reports the one actually bound;
// WindowsProxySettings writes exactly that value.
// The tests use other ports, because programs that remember 18080 would connect to them.
#ifndef RLNS_DEFAULT_PROXY_PORT
#define RLNS_DEFAULT_PROXY_PORT 18080
#endif
inline constexpr unsigned short kDefaultProxyPort = RLNS_DEFAULT_PROXY_PORT;
inline constexpr unsigned short kProxyPortAttempts = 10;
inline constexpr const char* kProxyHost = "127.0.0.1";
// Routing rule (PAC) served by the listener: only the inspected Epic hosts use the proxy.
inline constexpr const char* kPacPath = "/rlnamestudio.pac";

struct ProxyDiagnostics {
    struct Activity {
        std::string host;
        std::string route;
        std::string result;
        std::string detail;
        std::uint64_t timestamp_ms = 0;
        std::uint64_t duration_ms = 0;
    };
    // One profile response that carried the account displayName to Rocket League.
    struct NameRequest {
        std::uint64_t timestamp_ms = 0;
        std::string host;
        std::string path;   // query stripped, long IDs replaced with {id}
        std::string name;
        bool changed = false;
    };

    std::uint64_t total_connections = 0;
    std::uint64_t active_connections = 0;
    std::uint64_t intercepted_connections = 0;
    std::uint64_t tunneled_connections = 0;
    std::uint64_t failed_connections = 0;
    std::uint64_t rewritten_responses = 0;
    std::uint64_t rejected_connections = 0;
    // Last displayName actually handed to Rocket League (rewritten or already matching).
    std::string last_served_name;
    std::string last_served_host;
    std::uint64_t last_served_ms = 0;
    std::vector<NameRequest> name_requests; // newest first
    std::string last_host;
    std::string last_error;
    std::vector<Activity> recent_activity;
};

class ProxyServer {
public:
    explicit ProxyServer(CertificateManager& certs);
    ~ProxyServer();
    ProxyServer(const ProxyServer&) = delete;
    ProxyServer& operator=(const ProxyServer&) = delete;

    bool start(const std::string& display_name, std::string& error);
    void stop();
    bool is_running() const { return running_.load(); }
    unsigned short port() const { return port_.load(); }
    void update_name(const std::string& display_name);
    // Route for everything except the Epic hosts: empty means direct, otherwise the user's own
    // "host:port" proxy, so it keeps working while the Windows setting is borrowed.
    void set_other_route(const std::string& proxy);
    ProxyDiagnostics diagnostics() const;
    void reset_diagnostics();
    bool test_local_connection(std::string& error) const;

    // Used by connection handlers; public so the free helpers in proxy_server.cpp can reach them.
    void track_socket(SOCKET s);
    void untrack_socket(SOCKET s);
    std::shared_ptr<SSL_CTX> leaf_context(const std::string& host, std::string& error);
    SSL_CTX* upstream_context() const { return upstream_ctx_.get(); }
    std::string current_name();
    // The account the game logged in with; kept in memory only and never logged.
    void note_login(const std::string& account);
    std::string own_account();
    void note_rewrite() { rewritten_responses_.fetch_add(1); }
    void note_served(const std::string& name, const std::string& host, const std::string& target, bool changed);
    // Monotonic count of profile responses that carried displayName to the game. The UI uses
    // it to verify whether a Force refresh actually caused a new account lookup.
    std::uint64_t served_request_count() const { return served_request_count_.load(); }
    const std::atomic<bool>& running_flag() const { return running_; }

private:
    void accept_loop();
    void handle_client(SOCKET client);
    void worker_finished();
    std::string pac_script();
    void record_host(const std::string& host);
    void record_error(const std::string& error);
    void record_activity(const ProxyDiagnostics::Activity& activity);

    CertificateManager& certs_;
    std::atomic<bool> running_{false};
    std::atomic<bool> winsock_started_{false};
    std::atomic<SOCKET> listener_{INVALID_SOCKET};
    std::atomic<unsigned short> port_{kDefaultProxyPort};
    std::thread accept_thread_;

    std::mutex name_mutex_;
    std::string display_name_;
    std::string own_account_;
    std::string other_route_;

    // Every live socket (client and upstream) so stop() can unblock any pending read.
    std::mutex sockets_mutex_;
    std::unordered_set<SOCKET> live_sockets_;


    // Workers are detached; stop() waits for this count to reach zero.
    mutable std::mutex workers_mutex_;
    std::condition_variable workers_cv_;
    std::size_t active_workers_ = 0;

    // Built once per start(): loading the Windows trust store is the expensive part.
    std::shared_ptr<SSL_CTX> upstream_ctx_;
    std::mutex leaf_mutex_;
    std::unordered_map<std::string, std::shared_ptr<SSL_CTX>> leaf_contexts_;

    std::atomic<std::uint64_t> total_connections_{0};
    std::atomic<std::uint64_t> intercepted_connections_{0};
    std::atomic<std::uint64_t> tunneled_connections_{0};
    std::atomic<std::uint64_t> failed_connections_{0};
    std::atomic<std::uint64_t> rewritten_responses_{0};
    std::atomic<std::uint64_t> served_request_count_{0};
    std::atomic<std::uint64_t> rejected_connections_{0};
    mutable std::mutex diagnostics_mutex_;
    std::string last_host_;
    std::string last_error_;
    std::string last_served_name_;
    std::string last_served_host_;
    std::uint64_t last_served_ms_ = 0;
    std::deque<ProxyDiagnostics::NameRequest> name_requests_;
    std::deque<ProxyDiagnostics::Activity> recent_activity_;
};
