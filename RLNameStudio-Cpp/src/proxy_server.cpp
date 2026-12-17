#include "proxy_server.h"
#include "app_util.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
constexpr std::size_t kMaxHeaderBytes = 128 * 1024;
// Only JSON responses up to this size are buffered for the displayName rewrite;
// everything else is streamed straight through without being held in memory.
constexpr std::size_t kMaxRewriteBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxWorkers = 512;
constexpr std::size_t kMaxLeafContexts = 128;
constexpr std::size_t kMaxRecentActivity = 50;
constexpr DWORD kClientIdleTimeoutMs = 120000;
constexpr DWORD kUpstreamTimeoutMs = 60000;
constexpr auto kTunnelIdleTimeout = std::chrono::minutes(10);
// Only the endpoints that actually returned the account displayName in captured logs.
// Everything else (presence, friends, launcher, store, telemetry, voice) is tunnelled untouched.
constexpr std::string_view kEosApiHost = "api.epicgames.dev";
// The EOS SDK account lookup that returns displayName. Refresh method 2 targets exactly this
// path so it can force a fresh account fetch without disturbing other Epic traffic.
constexpr std::string_view kAccountServicePrefix = "account-public-service-";
constexpr std::string_view kAccountServiceSuffix = ".epicgames.com";
// Only this process's connections are inspected; the Epic launcher and every other app
// reaching the same hosts get a plain tunnel.
constexpr const wchar_t* kInspectedProcess = L"RocketLeague.exe";
constexpr std::string_view kConnectEstablished =
    "HTTP/1.1 200 Connection Established\r\nProxy-Agent: RLNameStudioCpp\r\n\r\n";

struct SSLFree { void operator()(SSL* p) const { if (p) SSL_free(p); } };
struct BioFree { void operator()(BIO* p) const { if (p) BIO_free(p); } };
struct X509Free { void operator()(X509* p) const { if (p) X509_free(p); } };
struct PkeyFree { void operator()(EVP_PKEY* p) const { if (p) EVP_PKEY_free(p); } };
using SSLPtr = std::unique_ptr<SSL, SSLFree>;
using BioPtr = std::unique_ptr<BIO, BioFree>;
using X509Ptr = std::unique_ptr<X509, X509Free>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyFree>;

std::shared_ptr<SSL_CTX> wrap_ctx(SSL_CTX* ctx) {
    return std::shared_ptr<SSL_CTX>(ctx, [](SSL_CTX* p) { if (p) SSL_CTX_free(p); });
}

std::string openssl_error_text() {
    const unsigned long code = ERR_get_error();
    ERR_clear_error();
    if (code == 0) return "OpenSSL did not provide additional detail.";
    char buffer[256]{};
    ERR_error_string_n(code, buffer, sizeof(buffer));
    return buffer;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
std::string trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(first, last - first + 1));
}
bool all_digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool is_target_host(std::string host) {
    host = lower(trim(host));
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host == kEosApiHost) return true;
    if (!host.starts_with(kAccountServicePrefix) || !host.ends_with(kAccountServiceSuffix)) return false;
    if (host.size() <= kAccountServicePrefix.size() + kAccountServiceSuffix.size()) return false;
    return std::all_of(host.begin(), host.end(), [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '-' || c == '.';
    });
}

// Owner PID of a loopback client connected to the proxy, from the TCP table. 0 if unknown.
DWORD loopback_client_pid(SOCKET client, unsigned short proxy_port) {
    sockaddr_in peer{};
    int peer_len = sizeof(peer);
    if (getpeername(client, reinterpret_cast<sockaddr*>(&peer), &peer_len) != 0 || peer.sin_family != AF_INET) return 0;
    std::vector<unsigned char> table;
    ULONG size = 0;
    DWORD rc = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && rc == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        table.resize(size);
        rc = GetExtendedTcpTable(table.empty() ? nullptr : table.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (rc != NO_ERROR || table.empty()) return 0;
    const auto* rows = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(table.data());
    for (DWORD i = 0; i < rows->dwNumEntries; ++i) {
        const auto& row = rows->table[i];
        if (row.dwLocalAddr == peer.sin_addr.s_addr &&
            static_cast<u_short>(row.dwLocalPort) == peer.sin_port &&
            ntohs(static_cast<u_short>(row.dwRemotePort)) == proxy_port) return row.dwOwningPid;
    }
    return 0;
}

std::wstring process_image_name(DWORD pid) {
    if (pid == 0) return {};
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::wstring name;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == pid) { name = entry.szExeFile; break; }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return name;
}

// ---------------------------------------------------------------------------
// Byte streams. One interface over plain sockets and TLS so HTTP framing is
// written once instead of once per transport.
// ---------------------------------------------------------------------------
class Stream {
public:
    virtual ~Stream() = default;
    // > 0 bytes read, 0 orderly end of stream, < 0 error or timeout.
    virtual int read_some(char* data, int len) = 0;
    virtual bool write_all(const char* data, std::size_t len) = 0;
    bool write_all(std::string_view text) { return write_all(text.data(), text.size()); }
};

class SocketStream final : public Stream {
public:
    using Stream::write_all;
    explicit SocketStream(SOCKET s) : s_(s) {}
    int read_some(char* data, int len) override {
        const int n = recv(s_, data, len, 0);
        return n > 0 ? n : (n == 0 ? 0 : -1);
    }
    bool write_all(const char* data, std::size_t len) override {
        std::size_t sent = 0;
        while (sent < len) {
            const int n = send(s_, data + sent, static_cast<int>(std::min<std::size_t>(len - sent, INT_MAX)), 0);
            if (n <= 0) return false;
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }
private:
    SOCKET s_;
};

class SslStream final : public Stream {
public:
    using Stream::write_all;
    explicit SslStream(SSL* ssl) : ssl_(ssl) {}
    int read_some(char* data, int len) override {
        const int n = SSL_read(ssl_, data, len);
        if (n > 0) return n;
        const int e = SSL_get_error(ssl_, n);
        ERR_clear_error();
        return e == SSL_ERROR_ZERO_RETURN ? 0 : -1;
    }
    bool write_all(const char* data, std::size_t len) override {
        std::size_t sent = 0;
        while (sent < len) {
            const int n = SSL_write(ssl_, data + sent, static_cast<int>(std::min<std::size_t>(len - sent, INT_MAX)));
            if (n <= 0) { ERR_clear_error(); return false; }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }
private:
    SSL* ssl_;
};

class Reader {
public:
    explicit Reader(Stream& s) : stream_(s) {}
    Stream& stream() { return stream_; }
    std::string& buffer() { return buf_; }

    int fill() {
        std::array<char, 16384> temp;
        const int n = stream_.read_some(temp.data(), static_cast<int>(temp.size()));
        if (n > 0) buf_.append(temp.data(), static_cast<std::size_t>(n));
        return n;
    }
    // Finds marker without rescanning bytes already searched.
    bool read_until(std::string_view marker, std::size_t max_bytes, std::size_t& pos) {
        std::size_t from = 0;
        for (;;) {
            pos = buf_.find(marker, from);
            if (pos != std::string::npos) return true;
            if (buf_.size() > max_bytes) return false;
            from = buf_.size() >= marker.size() ? buf_.size() - marker.size() + 1 : 0;
            if (fill() <= 0) return false;
        }
    }
    bool take_line(std::string& line) {
        std::size_t pos = 0;
        if (!read_until("\r\n", kMaxHeaderBytes, pos)) return false;
        line.assign(buf_, 0, pos);
        buf_.erase(0, pos + 2);
        return true;
    }
private:
    Stream& stream_;
    std::string buf_;
};

// ---------------------------------------------------------------------------
// HTTP/1.1 heads and body framing.
// ---------------------------------------------------------------------------
struct Header {
    std::string name;
    std::string value;
};
struct HttpHead {
    std::string start_line;
    std::vector<Header> headers;
    std::string method;   // requests
    std::string target;   // requests
    std::string version;  // requests
    int status = 0;       // responses
};

std::string header_value(const HttpHead& msg, std::string_view name) {
    const std::string target = lower(std::string(name));
    for (const auto& h : msg.headers) if (lower(h.name) == target) return h.value;
    return {};
}
bool header_has_token(const HttpHead& msg, std::string_view name, std::string_view token) {
    return lower(header_value(msg, name)).find(token) != std::string::npos;
}
void set_header(HttpHead& msg, const std::string& name, const std::string& value) {
    const std::string target = lower(name);
    bool used = false;
    std::vector<Header> out;
    out.reserve(msg.headers.size() + 1);
    for (auto& h : msg.headers) {
        if (lower(h.name) != target) { out.push_back(std::move(h)); continue; }
        if (!used) { h.value = value; out.push_back(std::move(h)); used = true; }
    }
    if (!used) out.push_back({name, value});
    msg.headers = std::move(out);
}
void remove_header(HttpHead& msg, std::string_view name) {
    const std::string target = lower(std::string(name));
    std::erase_if(msg.headers, [&](const Header& h) { return lower(h.name) == target; });
}
std::string serialize_head(const HttpHead& msg) {
    std::string out = msg.start_line + "\r\n";
    for (const auto& h : msg.headers) out += h.name + ": " + h.value + "\r\n";
    out += "\r\n";
    return out;
}

bool parse_head_block(std::string_view block, HttpHead& msg, bool is_response) {
    msg = HttpHead{};
    std::size_t pos = 0;
    bool first = true;
    while (pos <= block.size()) {
        std::size_t end = block.find("\r\n", pos);
        if (end == std::string_view::npos) end = block.size();
        std::string_view line = block.substr(pos, end - pos);
        pos = end + 2;
        if (first) {
            msg.start_line = std::string(line);
            first = false;
            continue;
        }
        if (line.empty()) continue;
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) continue;
        msg.headers.push_back({trim(line.substr(0, colon)), trim(line.substr(colon + 1))});
    }
    if (msg.start_line.empty()) return false;
    const auto sp1 = msg.start_line.find(' ');
    if (sp1 == std::string::npos) return false;
    if (is_response) {
        const std::string_view rest = std::string_view(msg.start_line).substr(sp1 + 1);
        const std::string_view code = rest.substr(0, std::min<std::size_t>(3, rest.size()));
        const auto conv = std::from_chars(code.data(), code.data() + code.size(), msg.status);
        return conv.ec == std::errc{} && msg.status >= 100 && msg.status <= 999;
    }
    const auto sp2 = msg.start_line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return false;
    msg.method = msg.start_line.substr(0, sp1);
    msg.target = msg.start_line.substr(sp1 + 1, sp2 - sp1 - 1);
    msg.version = msg.start_line.substr(sp2 + 1);
    return !msg.method.empty() && !msg.target.empty() && !msg.version.empty();
}

bool read_head(Reader& reader, HttpHead& msg, bool is_response) {
    // RFC 9112 2.2: tolerate empty lines before a start line.
    for (;;) {
        auto& buf = reader.buffer();
        while (buf.starts_with("\r\n")) buf.erase(0, 2);
        if (buf.size() >= 2 || (!buf.empty() && buf[0] != '\r')) break;
        if (reader.fill() <= 0) return false;
    }
    std::size_t end = 0;
    if (!reader.read_until("\r\n\r\n", kMaxHeaderBytes, end)) return false;
    const bool ok = parse_head_block(std::string_view(reader.buffer()).substr(0, end), msg, is_response);
    reader.buffer().erase(0, end + 4);
    return ok;
}

struct Framing {
    enum class Kind { None, Length, Chunked, UntilClose };
    Kind kind = Kind::None;
    std::uint64_t length = 0;
};

// Rejects conflicting Content-Length values; strips Content-Length when chunked wins.
bool determine_framing(HttpHead& msg, bool is_response, const std::string& request_method, Framing& framing) {
    framing = {};
    if (is_response) {
        if (request_method == "HEAD" || (msg.status >= 100 && msg.status < 200) || msg.status == 204 || msg.status == 304) return true;
        if (request_method == "CONNECT" && msg.status >= 200 && msg.status < 300) return true;
    }
    if (header_has_token(msg, "transfer-encoding", "chunked")) {
        remove_header(msg, "content-length");
        framing.kind = Framing::Kind::Chunked;
        return true;
    }
    std::optional<std::uint64_t> length;
    for (const auto& h : msg.headers) {
        if (lower(h.name) != "content-length") continue;
        std::uint64_t value = 0;
        const auto conv = std::from_chars(h.value.data(), h.value.data() + h.value.size(), value);
        if (conv.ec != std::errc{} || conv.ptr != h.value.data() + h.value.size()) return false;
        if (length && *length != value) return false;
        length = value;
    }
    if (length) {
        framing.kind = *length == 0 ? Framing::Kind::None : Framing::Kind::Length;
        framing.length = *length;
        return true;
    }
    if (is_response) framing.kind = Framing::Kind::UntilClose;
    return true;
}

bool parse_chunk_size(std::string_view line, std::uint64_t& size) {
    const auto semicolon = line.find(';');
    const std::string token = trim(line.substr(0, semicolon));
    const auto conv = std::from_chars(token.data(), token.data() + token.size(), size, 16);
    return !token.empty() && conv.ec == std::errc{} && conv.ptr == token.data() + token.size();
}

bool forward_exact(Reader& in, Stream& out, std::uint64_t amount) {
    while (amount > 0) {
        auto& buf = in.buffer();
        if (buf.empty() && in.fill() <= 0) return false;
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), amount));
        if (!out.write_all(buf.data(), take)) return false;
        buf.erase(0, take);
        amount -= take;
    }
    return true;
}

bool forward_chunk_data(Reader& in, Stream& out, std::uint64_t size) {
    if (!forward_exact(in, out, size)) return false;
    auto& buf = in.buffer();
    while (buf.size() < 2) if (in.fill() <= 0) return false;
    if (buf.compare(0, 2, "\r\n") != 0) return false;
    if (!out.write_all("\r\n", 2)) return false;
    buf.erase(0, 2);
    return true;
}

bool forward_chunked(Reader& in, Stream& out) {
    for (;;) {
        std::string line;
        if (!in.take_line(line)) return false;
        std::uint64_t size = 0;
        if (!parse_chunk_size(line, size)) return false;
        line += "\r\n";
        if (!out.write_all(line)) return false;
        if (size == 0) {
            for (;;) {
                std::string trailer;
                if (!in.take_line(trailer)) return false;
                trailer += "\r\n";
                if (!out.write_all(trailer)) return false;
                if (trailer.size() == 2) return true;
            }
        }
        if (!forward_chunk_data(in, out, size)) return false;
    }
}

bool forward_until_close(Reader& in, Stream& out) {
    auto& buf = in.buffer();
    if (!buf.empty()) {
        if (!out.write_all(buf)) return false;
        buf.clear();
    }
    std::array<char, 16384> temp{};
    for (;;) {
        const int n = in.stream().read_some(temp.data(), static_cast<int>(temp.size()));
        if (n == 0) return true;
        if (n < 0) return false;
        if (!out.write_all(temp.data(), static_cast<std::size_t>(n))) return false;
    }
}

bool forward_body(Reader& in, Stream& out, const Framing& framing) {
    switch (framing.kind) {
    case Framing::Kind::None: return true;
    case Framing::Kind::Length: return forward_exact(in, out, framing.length);
    case Framing::Kind::Chunked: return forward_chunked(in, out);
    case Framing::Kind::UntilClose: return forward_until_close(in, out);
    }
    return false;
}

bool buffer_length_body(Reader& in, std::uint64_t length, std::string& body) {
    auto& buf = in.buffer();
    while (buf.size() < length) if (in.fill() <= 0) return false;
    body.assign(buf, 0, static_cast<std::size_t>(length));
    buf.erase(0, static_cast<std::size_t>(length));
    return true;
}

enum class BufferResult { Complete, Overflow, Failed };

// Buffers a chunked body (raw wire form and decoded) up to limit. On Overflow, raw holds
// every chunk consumed so far plus the size line of `pending_chunk`, whose data is still
// unread, so the caller can switch to streaming without losing bytes.
BufferResult buffer_chunked_body(Reader& in, std::string& raw, std::string& decoded,
                                 std::size_t limit, std::uint64_t& pending_chunk) {
    for (;;) {
        std::string line;
        if (!in.take_line(line)) return BufferResult::Failed;
        std::uint64_t size = 0;
        if (!parse_chunk_size(line, size)) return BufferResult::Failed;
        raw += line + "\r\n";
        if (size == 0) {
            for (;;) {
                std::string trailer;
                if (!in.take_line(trailer)) return BufferResult::Failed;
                raw += trailer + "\r\n";
                if (trailer.empty()) return BufferResult::Complete;
                if (raw.size() > kMaxHeaderBytes + decoded.size()) return BufferResult::Failed;
            }
        }
        if (size > limit - decoded.size()) { pending_chunk = size; return BufferResult::Overflow; }
        auto& buf = in.buffer();
        while (buf.size() < size + 2) if (in.fill() <= 0) return BufferResult::Failed;
        if (buf.compare(static_cast<std::size_t>(size), 2, "\r\n") != 0) return BufferResult::Failed;
        decoded.append(buf, 0, static_cast<std::size_t>(size));
        raw.append(buf, 0, static_cast<std::size_t>(size) + 2);
        buf.erase(0, static_cast<std::size_t>(size) + 2);
    }
}

bool is_json_type(const std::string& content_type) {
    const auto semi = content_type.find(';');
    const auto media = lower(trim(std::string_view(content_type).substr(0, semi)));
    return media == "application/json" || (media.size() > 5 && media.ends_with("+json"));
}

enum class NameResult { NoProfile, AlreadySet, Changed };

NameResult modify_profile_json(std::string& body, const std::string& desired) {
    // Cheap reject before a full parse: almost no responses carry the field.
    if (body.find("\"displayName\"") == std::string::npos) return NameResult::NoProfile;
    try {
        auto value = nlohmann::json::parse(body);
        nlohmann::json* profile = nullptr;
        if (value.is_object() && value.contains("displayName") && value["displayName"].is_string()) profile = &value;
        // A one-entry array is the player's own lookup; longer arrays are batch lookups
        // (friends, party members) and are never touched.
        else if (value.is_array() && value.size() == 1 && value[0].is_object() && value[0].contains("displayName") && value[0]["displayName"].is_string()) profile = &value[0];
        if (!profile) return NameResult::NoProfile;
        if ((*profile)["displayName"].get<std::string>() == desired) return NameResult::AlreadySet;
        (*profile)["displayName"] = desired;
        body = value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        return NameResult::Changed;
    } catch (const std::exception&) {
        return NameResult::NoProfile; // Invalid or unsupported JSON passes through unchanged.
    }
}

void set_socket_timeouts(SOCKET s, DWORD timeout_ms) {
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
}
void set_nodelay(SOCKET s) {
    BOOL on = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
}

// Closes and unregisters an upstream socket on every exit path.
class TrackedSocket {
public:
    TrackedSocket(ProxyServer& server, SOCKET s) : server_(server), s_(s) {}
    ~TrackedSocket() { reset(); }
    TrackedSocket(const TrackedSocket&) = delete;
    TrackedSocket& operator=(const TrackedSocket&) = delete;
    SOCKET get() const { return s_; }
    explicit operator bool() const { return s_ != INVALID_SOCKET; }
    void reset() {
        if (s_ == INVALID_SOCKET) return;
        server_.untrack_socket(s_);
        closesocket(s_);
        s_ = INVALID_SOCKET;
    }
private:
    ProxyServer& server_;
    SOCKET s_;
};

SOCKET connect_tcp(ProxyServer& server, const std::string& host, const std::string& port, std::string& error) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* results = nullptr;
    const int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &results);
    if (rc != 0) { error = "DNS lookup failed for " + host + ": " + gai_strerrorA(rc); return INVALID_SOCKET; }
    SOCKET out = INVALID_SOCKET;
    int last_error = 0;
    for (addrinfo* item = results; item && server.is_running(); item = item->ai_next) {
        SOCKET sock = socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (sock == INVALID_SOCKET) continue;
        server.track_socket(sock);
        set_socket_timeouts(sock, kUpstreamTimeoutMs);
        set_nodelay(sock);
        if (connect(sock, item->ai_addr, static_cast<int>(item->ai_addrlen)) == 0) { out = sock; break; }
        last_error = WSAGetLastError();
        server.untrack_socket(sock);
        closesocket(sock);
    }
    freeaddrinfo(results);
    if (out == INVALID_SOCKET) {
        error = server.is_running()
            ? "Could not connect to upstream host " + host + ":" + port + " (Winsock error " + std::to_string(last_error) + ")."
            : "The proxy stopped while connecting to " + host + ".";
    }
    return out;
}

bool parse_authority(std::string authority, const std::string& default_port, std::string& host, std::string& port) {
    port = default_port;
    if (authority.empty()) return false;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos) return false;
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return false;
            port = authority.substr(close + 2);
        }
    } else {
        const auto colon = authority.rfind(':');
        if (colon != std::string::npos && authority.find(':') == colon) {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
        } else host = authority;
    }
    host = lower(trim(host));
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty() || !all_digits(port) || port.size() > 5) return false;
    const unsigned long numeric = std::stoul(port);
    if (numeric == 0 || numeric > 65535) return false;
    port = std::to_string(numeric);
    return true;
}

// True when a destination is this proxy itself; forwarding there would loop forever.
bool is_self_destination(const std::string& host, const std::string& port, unsigned short proxy_port) {
    if (port != std::to_string(proxy_port)) return false;
    return host == "localhost" || host == "::1" || host == "0.0.0.0" || host.rfind("127.", 0) == 0;
}

// ---------------------------------------------------------------------------
// TLS inspection of allowlisted hosts.
// ---------------------------------------------------------------------------
bool prepare_leaf_ctx(const std::string& cert_pem, const std::string& key_pem, std::shared_ptr<SSL_CTX>& out, std::string& error) {
    auto context = wrap_ctx(SSL_CTX_new(TLS_server_method()));
    if (!context) { error = "Could not create TLS server context."; return false; }
    SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION);
    SSL_CTX_set_options(context.get(), SSL_OP_IGNORE_UNEXPECTED_EOF);
    BioPtr cert_bio(BIO_new_mem_buf(cert_pem.data(), static_cast<int>(cert_pem.size())));
    BioPtr key_bio(BIO_new_mem_buf(key_pem.data(), static_cast<int>(key_pem.size())));
    X509Ptr cert(cert_bio ? PEM_read_bio_X509(cert_bio.get(), nullptr, nullptr, nullptr) : nullptr);
    PkeyPtr key(key_bio ? PEM_read_bio_PrivateKey(key_bio.get(), nullptr, nullptr, nullptr) : nullptr);
    if (!cert || !key || SSL_CTX_use_certificate(context.get(), cert.get()) != 1 ||
        SSL_CTX_use_PrivateKey(context.get(), key.get()) != 1 || SSL_CTX_check_private_key(context.get()) != 1) {
        error = "Could not load the per-host TLS certificate: " + openssl_error_text();
        return false;
    }
    SSL_CTX_set_alpn_select_cb(context.get(), [](SSL*, const unsigned char** out_proto, unsigned char* outlen,
                                                 const unsigned char* in, unsigned int inlen, void*) -> int {
        static const unsigned char protocol[] = {8, 'h','t','t','p','/','1','.','1'};
        unsigned char* selected = nullptr;
        unsigned char selected_len = 0;
        if (SSL_select_next_proto(&selected, &selected_len, protocol, sizeof(protocol), in, inlen) == OPENSSL_NPN_NEGOTIATED) {
            *out_proto = selected; *outlen = selected_len; return SSL_TLSEXT_ERR_OK;
        }
        return SSL_TLSEXT_ERR_NOACK;
    }, nullptr);
    out = std::move(context);
    return true;
}

bool make_upstream_ctx(CertificateManager& certs, std::shared_ptr<SSL_CTX>& out, std::string& error) {
    auto context = wrap_ctx(SSL_CTX_new(TLS_client_method()));
    if (!context) { error = "Could not create upstream TLS context."; return false; }
    SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION);
    SSL_CTX_set_options(context.get(), SSL_OP_IGNORE_UNEXPECTED_EOF);
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
    if (!certs.add_windows_trust_to_store(SSL_CTX_get_cert_store(context.get()), error)) return false;
    static const unsigned char alpn[] = {8, 'h','t','t','p','/','1','.','1'};
    if (SSL_CTX_set_alpn_protos(context.get(), alpn, sizeof(alpn)) != 0) {
        error = "Could not configure upstream HTTP/1.1 ALPN.";
        return false;
    }
    out = std::move(context);
    return true;
}

enum class TlsRead { Data, Nothing, Closed };

TlsRead tls_pump_once(SSL* from, SSL* to) {
    std::array<char, 16384> temp{};
    const int n = SSL_read(from, temp.data(), static_cast<int>(temp.size()));
    if (n > 0) {
        SslStream out(to);
        return out.write_all(temp.data(), static_cast<std::size_t>(n)) ? TlsRead::Data : TlsRead::Closed;
    }
    const int e = SSL_get_error(from, n);
    ERR_clear_error();
    // Without AUTO_RETRY a non-application record (session ticket, key update) reports WANT_READ.
    return (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) ? TlsRead::Nothing : TlsRead::Closed;
}

// Bidirectional relay after a 101 Switching Protocols (WebSocket) on an inspected host.
void bridge_tls(SSL* client, SOCKET client_socket, Reader& client_reader,
                SSL* upstream, SOCKET upstream_socket, Reader& upstream_reader,
                const std::atomic<bool>& running) {
    if (!client_reader.buffer().empty()) {
        if (!upstream_reader.stream().write_all(client_reader.buffer())) return;
        client_reader.buffer().clear();
    }
    if (!upstream_reader.buffer().empty()) {
        if (!client_reader.stream().write_all(upstream_reader.buffer())) return;
        upstream_reader.buffer().clear();
    }
    SSL_clear_mode(client, SSL_MODE_AUTO_RETRY);
    SSL_clear_mode(upstream, SSL_MODE_AUTO_RETRY);
    auto last_traffic = std::chrono::steady_clock::now();
    while (running.load()) {
        bool moved = false;
        while (SSL_pending(client) > 0) {
            const auto r = tls_pump_once(client, upstream);
            if (r == TlsRead::Closed) return;
            if (r == TlsRead::Nothing) break;
            moved = true;
        }
        while (SSL_pending(upstream) > 0) {
            const auto r = tls_pump_once(upstream, client);
            if (r == TlsRead::Closed) return;
            if (r == TlsRead::Nothing) break;
            moved = true;
        }
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(client_socket, &read_set);
        FD_SET(upstream_socket, &read_set);
        timeval wait{moved ? 0 : 1, 0};
        const int ready = select(0, &read_set, nullptr, nullptr, &wait);
        if (ready == SOCKET_ERROR) return;
        if (ready == 0) {
            if (!moved && std::chrono::steady_clock::now() - last_traffic > kTunnelIdleTimeout) return;
            if (moved) last_traffic = std::chrono::steady_clock::now();
            continue;
        }
        if (FD_ISSET(client_socket, &read_set) && tls_pump_once(client, upstream) == TlsRead::Closed) return;
        if (FD_ISSET(upstream_socket, &read_set) && tls_pump_once(upstream, client) == TlsRead::Closed) return;
        last_traffic = std::chrono::steady_clock::now();
    }
}

bool tls_intercept(ProxyServer& server, SOCKET client_socket, const std::string& host, const std::string& port,
                   std::string& error) {
    const auto leaf = server.leaf_context(host, error);
    if (!leaf) return false;
    SSLPtr client_ssl(SSL_new(leaf.get()));
    if (!client_ssl || SSL_set_fd(client_ssl.get(), static_cast<int>(client_socket)) != 1) {
        error = "Could not initialize local TLS connection.";
        return false;
    }
    if (SSL_accept(client_ssl.get()) != 1) {
        ERR_clear_error();
        error = "Client rejected or failed the local TLS handshake (the app's CA may not be trusted).";
        return false;
    }

    TrackedSocket upstream_socket(server, connect_tcp(server, host, port, error));
    if (!upstream_socket) return false;
    SSLPtr upstream_ssl(SSL_new(server.upstream_context()));
    if (!upstream_ssl || SSL_set_fd(upstream_ssl.get(), static_cast<int>(upstream_socket.get())) != 1) {
        error = "Could not initialize the verified upstream TLS connection.";
        return false;
    }
    if (SSL_set_tlsext_host_name(upstream_ssl.get(), host.c_str()) != 1 || SSL_set1_host(upstream_ssl.get(), host.c_str()) != 1) {
        error = "Could not enable upstream host verification.";
        return false;
    }
    if (SSL_connect(upstream_ssl.get()) != 1) {
        error = "Verified upstream TLS handshake failed: " + openssl_error_text();
        return false;
    }

    SslStream client_stream(client_ssl.get());
    SslStream upstream_stream(upstream_ssl.get());
    Reader client_reader(client_stream);
    Reader upstream_reader(upstream_stream);
    const auto& running = server.running_flag();

    while (running.load()) {
        HttpHead request;
        if (!read_head(client_reader, request, false)) break; // Idle keep-alive close is the normal end.
        Framing request_framing;
        if (!determine_framing(request, false, {}, request_framing)) {
            client_stream.write_all("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            error = "Rejected a request with conflicting body framing from the client.";
            return false;
        }
        const bool expect_continue = header_has_token(request, "expect", "100-continue");
        if (expect_continue) {
            remove_header(request, "expect");
            if (!client_stream.write_all("HTTP/1.1 100 Continue\r\n\r\n")) break;
        }
        // Identity encoding keeps JSON readable for the bounded displayName rewrite.
        set_header(request, "Accept-Encoding", "identity");
        if (!upstream_stream.write_all(serialize_head(request)) || !forward_body(client_reader, upstream_stream, request_framing)) {
            error = "Could not forward a request to " + host + ".";
            return false;
        }

        bool close_after = header_has_token(request, "connection", "close");
        for (;;) {
            HttpHead response;
            if (!read_head(upstream_reader, response, true)) {
                error = "Upstream " + host + " closed the connection before sending a complete response.";
                return false;
            }
            if (response.status == 101) {
                if (!client_stream.write_all(serialize_head(response))) return true;
                bridge_tls(client_ssl.get(), client_socket, client_reader,
                           upstream_ssl.get(), upstream_socket.get(), upstream_reader, running);
                return true;
            }
            if (response.status >= 100 && response.status < 200) {
                if (!(response.status == 100 && expect_continue) && !client_stream.write_all(serialize_head(response))) return true;
                continue;
            }

            Framing framing;
            if (!determine_framing(response, true, request.method, framing)) {
                error = "Upstream " + host + " sent conflicting Content-Length values.";
                return false;
            }
            const auto encoding = lower(header_value(response, "content-encoding"));
            const bool candidate = (encoding.empty() || encoding == "identity") &&
                is_json_type(header_value(response, "content-type")) &&
                ((framing.kind == Framing::Kind::Length && framing.length <= kMaxRewriteBytes) ||
                 framing.kind == Framing::Kind::Chunked);

            bool sent = false;
            if (candidate) {
                std::string body, raw;
                bool complete = true;
                if (framing.kind == Framing::Kind::Length) {
                    if (!buffer_length_body(upstream_reader, framing.length, body)) {
                        error = "Upstream " + host + " ended a response early.";
                        return false;
                    }
                } else {
                    std::uint64_t pending = 0;
                    const auto result = buffer_chunked_body(upstream_reader, raw, body, kMaxRewriteBytes, pending);
                    if (result == BufferResult::Failed) {
                        error = "Upstream " + host + " sent a malformed chunked response.";
                        return false;
                    }
                    if (result == BufferResult::Overflow) {
                        complete = false;
                        if (!client_stream.write_all(serialize_head(response) + raw) ||
                            !forward_chunk_data(upstream_reader, client_stream, pending) ||
                            !forward_chunked(upstream_reader, client_stream)) {
                            error = "Could not stream a large response from " + host + ".";
                            return false;
                        }
                        sent = true;
                    }
                }
                if (complete) {
                    std::string wire_body;
                    const std::string desired = server.current_name();
                    const NameResult name_result = modify_profile_json(body, desired);
                    if (name_result != NameResult::NoProfile) {
                        server.note_served(desired, host, request.target, name_result == NameResult::Changed);
                        // Name responses must not be reused from any HTTP cache or revalidated
                        // into a 304: every time the game asks, it should get the current name.
                        remove_header(response, "etag");
                        remove_header(response, "last-modified");
                        remove_header(response, "expires");
                        remove_header(response, "age");
                        set_header(response, "Cache-Control", "no-store");
                    }
                    if (name_result == NameResult::Changed) {
                        remove_header(response, "transfer-encoding");
                        remove_header(response, "content-encoding");
                        remove_header(response, "etag");
                        remove_header(response, "content-md5");
                        remove_header(response, "digest");
                        set_header(response, "Content-Length", std::to_string(body.size()));
                        wire_body = std::move(body);
                        server.note_rewrite();
                    } else {
                        wire_body = framing.kind == Framing::Kind::Chunked ? std::move(raw) : std::move(body);
                    }
                    if (!client_stream.write_all(serialize_head(response) + wire_body)) return true;
                    sent = true;
                }
            }
            if (!sent) {
                if (!client_stream.write_all(serialize_head(response))) return true;
                if (!forward_body(upstream_reader, client_stream, framing)) {
                    error = "Upstream " + host + " ended a streamed response early.";
                    return false;
                }
            }
            if (framing.kind == Framing::Kind::UntilClose || header_has_token(response, "connection", "close")) close_after = true;
            break;
        }
        if (close_after) break;
    }
    SSL_shutdown(client_ssl.get());
    SSL_shutdown(upstream_ssl.get());
    ERR_clear_error();
    return true;
}

// ---------------------------------------------------------------------------
// Byte-for-byte tunnel for every other CONNECT destination.
// ---------------------------------------------------------------------------
bool relay_tunnel(ProxyServer& server, SOCKET client, std::string pending_client_bytes,
                  const std::string& host, const std::string& port, std::string& error) {
    TrackedSocket upstream(server, connect_tcp(server, host, port, error));
    if (!upstream) {
        SocketStream(client).write_all("HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return false;
    }
    SocketStream client_stream(client);
    SocketStream upstream_stream(upstream.get());
    if (!client_stream.write_all(kConnectEstablished)) { error = "Could not reply to the CONNECT request."; return false; }
    if (!pending_client_bytes.empty() && !upstream_stream.write_all(pending_client_bytes)) return true;

    std::array<char, 16384> buffer{};
    bool client_open = true, upstream_open = true;
    auto last_traffic = std::chrono::steady_clock::now();
    const auto& running = server.running_flag();
    while ((client_open || upstream_open) && running.load()) {
        fd_set sockets;
        FD_ZERO(&sockets);
        if (client_open) FD_SET(client, &sockets);
        if (upstream_open) FD_SET(upstream.get(), &sockets);
        timeval timeout{1, 0};
        const int ready = select(0, &sockets, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) break;
        if (ready == 0) {
            if (std::chrono::steady_clock::now() - last_traffic > kTunnelIdleTimeout) break;
            continue;
        }
        last_traffic = std::chrono::steady_clock::now();
        if (client_open && FD_ISSET(client, &sockets)) {
            const int n = recv(client, buffer.data(), static_cast<int>(buffer.size()), 0);
            if (n <= 0) { client_open = false; shutdown(upstream.get(), SD_SEND); }
            else if (!upstream_stream.write_all(buffer.data(), static_cast<std::size_t>(n))) break;
        }
        if (upstream_open && FD_ISSET(upstream.get(), &sockets)) {
            const int n = recv(upstream.get(), buffer.data(), static_cast<int>(buffer.size()), 0);
            if (n <= 0) { upstream_open = false; shutdown(client, SD_SEND); }
            else if (!client_stream.write_all(buffer.data(), static_cast<std::size_t>(n))) break;
        }
    }
    error.clear();
    return true;
}

// ---------------------------------------------------------------------------
// Ordinary HTTP proxy requests: one request per connection, body streamed.
// ---------------------------------------------------------------------------
bool relay_plain_http(ProxyServer& server, SOCKET client, Reader& client_reader, HttpHead request, std::string& host, std::string& error) {
    std::string port = "80";
    std::string path = request.target;
    if (lower(request.target).rfind("http://", 0) == 0) {
        const std::string rest = request.target.substr(7);
        const auto path_start = rest.find_first_of("/?#");
        const std::string authority = path_start == std::string::npos ? rest : rest.substr(0, path_start);
        path = path_start == std::string::npos ? "/" : rest.substr(path_start);
        if (!path.empty() && path.front() == '?') path = "/" + path;
        if (const auto fragment = path.find('#'); fragment != std::string::npos) path.resize(fragment);
        if (path.empty()) path = "/";
        if (!parse_authority(authority, "80", host, port)) { error = "Invalid HTTP upstream host or port."; return false; }
    } else {
        if (request.target.rfind("/", 0) != 0 || !parse_authority(header_value(request, "host"), "80", host, port)) {
            error = "This proxy supports ordinary HTTP requests using an absolute URL or an origin path with a Host header.";
            return false;
        }
    }

    SocketStream client_stream(client);
    if (is_self_destination(host, port, server.port())) {
        client_stream.write_all("HTTP/1.1 508 Loop Detected\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        error = "Refused a request addressed to the proxy itself (another program is using this port as a server).";
        return false;
    }
    Framing request_framing;
    if (!determine_framing(request, false, {}, request_framing)) {
        client_stream.write_all("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        error = "Rejected an HTTP request with conflicting body framing.";
        return false;
    }
    if (header_has_token(request, "expect", "100-continue")) {
        remove_header(request, "expect");
        if (!client_stream.write_all("HTTP/1.1 100 Continue\r\n\r\n")) { error = "Could not acknowledge HTTP Expect: 100-continue."; return false; }
    }

    TrackedSocket upstream(server, connect_tcp(server, host, port, error));
    if (!upstream) {
        client_stream.write_all("HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return false;
    }
    SocketStream upstream_stream(upstream.get());
    request.start_line = request.method + " " + path + " " + request.version;
    remove_header(request, "proxy-connection");
    remove_header(request, "proxy-authorization");
    remove_header(request, "proxy-authenticate");
    remove_header(request, "keep-alive");
    set_header(request, "Connection", "close");
    if (!upstream_stream.write_all(serialize_head(request)) || !forward_body(client_reader, upstream_stream, request_framing)) {
        error = "Could not forward HTTP request to " + host + ".";
        return false;
    }
    Reader upstream_reader(upstream_stream);
    if (!forward_until_close(upstream_reader, client_stream) && server.is_running()) {
        error = "The HTTP response from " + host + " ended abnormally.";
        return false;
    }
    error.clear();
    return true;
}

} // namespace

ProxyServer::ProxyServer(CertificateManager& certs) : certs_(certs) {}
ProxyServer::~ProxyServer() { stop(); }

bool ProxyServer::start(const std::string& display_name, std::string& error) {
    if (running_.load()) { update_name(display_name); error.clear(); return true; }

    std::shared_ptr<SSL_CTX> upstream;
    if (!make_upstream_ctx(certs_, upstream, error)) return false;

    WSADATA data{};
    const int wsa = WSAStartup(MAKEWORD(2, 2), &data);
    if (wsa != 0) { error = "Winsock initialization failed (" + std::to_string(wsa) + ")."; return false; }
    winsock_started_ = true;
    auto fail = [&](std::string message) {
        error = std::move(message);
        WSACleanup();
        winsock_started_ = false;
        return false;
    };

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return fail("Could not create the listener socket (" + std::to_string(WSAGetLastError()) + ").");
    // Exclusive bind: no other process can hijack the port while the proxy owns it.
    BOOL exclusive = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    unsigned short bound_port = 0;
    int last_code = 0;
    for (unsigned short offset = 0; offset < kProxyPortAttempts && bound_port == 0; ++offset) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<unsigned short>(kDefaultProxyPort + offset));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) bound_port = static_cast<unsigned short>(kDefaultProxyPort + offset);
        else last_code = WSAGetLastError();
    }
    if (bound_port == 0 || listen(listener, SOMAXCONN) == SOCKET_ERROR) {
        const int code = bound_port == 0 ? last_code : WSAGetLastError();
        closesocket(listener);
        return fail(std::string("Could not bind to ") + kProxyHost + " on ports " + std::to_string(kDefaultProxyPort) + "-" +
                    std::to_string(kDefaultProxyPort + kProxyPortAttempts - 1) +
                    "; other programs own them. Winsock error " + std::to_string(code) + ".");
    }
    if (bound_port != kDefaultProxyPort) {
        app::log_line("WARN", "Port " + std::to_string(kDefaultProxyPort) + " is owned by another program; using " + std::to_string(bound_port) + " instead.");
    }
    port_.store(bound_port);
    { std::lock_guard guard(name_mutex_); display_name_ = display_name; }
    upstream_ctx_ = std::move(upstream);
    listener_.store(listener);
    running_ = true;
    try { accept_thread_ = std::thread(&ProxyServer::accept_loop, this); }
    catch (const std::exception& e) {
        running_ = false;
        SOCKET failed = listener_.exchange(INVALID_SOCKET);
        if (failed != INVALID_SOCKET) closesocket(failed);
        upstream_ctx_.reset();
        return fail(e.what());
    }
    app::log_line("INFO", std::string("Native C++ proxy listening on ") + kProxyHost + ":" + std::to_string(bound_port) + ".");
    error.clear();
    return true;
}

void ProxyServer::set_other_route(const std::string& proxy) {
    std::lock_guard guard(name_mutex_);
    other_route_ = proxy;
}

// Must match is_target_host().
std::string ProxyServer::pac_script() {
    std::string other = "DIRECT";
    {
        std::lock_guard guard(name_mutex_);
        if (!other_route_.empty()) other = "PROXY " + other_route_;
    }
    return "function FindProxyForURL(url, host) {\n"
           "  host = host.toLowerCase();\n"
           "  if (host == \"" + std::string(kEosApiHost) + "\" || shExpMatch(host, \"" +
           std::string(kAccountServicePrefix) + "*" + std::string(kAccountServiceSuffix) + "\"))\n"
           "    return \"PROXY " + std::string(kProxyHost) + ":" + std::to_string(port_.load()) + "\";\n"
           "  if (isPlainHostName(host) || shExpMatch(host, \"127.*\") || shExpMatch(host, \"10.*\") ||\n"
           "      shExpMatch(host, \"192.168.*\") || shExpMatch(host, \"169.254.*\")) return \"DIRECT\";\n"
           "  return \"" + other + "\";\n"
           "}\n";
}

void ProxyServer::update_name(const std::string& display_name) {
    std::lock_guard guard(name_mutex_);
    display_name_ = display_name;
}
std::string ProxyServer::current_name() {
    std::lock_guard guard(name_mutex_);
    return display_name_;
}

void ProxyServer::track_socket(SOCKET s) {
    std::lock_guard guard(sockets_mutex_);
    live_sockets_.insert(s);
}
void ProxyServer::untrack_socket(SOCKET s) {
    std::lock_guard guard(sockets_mutex_);
    live_sockets_.erase(s);
}

std::shared_ptr<SSL_CTX> ProxyServer::leaf_context(const std::string& host, std::string& error) {
    std::lock_guard guard(leaf_mutex_);
    if (const auto found = leaf_contexts_.find(host); found != leaf_contexts_.end()) return found->second;
    std::string cert_pem, key_pem;
    if (!certs_.make_leaf_pem(host, cert_pem, key_pem, error)) return nullptr;
    std::shared_ptr<SSL_CTX> context;
    if (!prepare_leaf_ctx(cert_pem, key_pem, context, error)) return nullptr;
    if (leaf_contexts_.size() >= kMaxLeafContexts) leaf_contexts_.clear();
    leaf_contexts_.emplace(host, context);
    return context;
}

ProxyDiagnostics ProxyServer::diagnostics() const {
    ProxyDiagnostics result;
    result.total_connections = total_connections_.load();
    result.intercepted_connections = intercepted_connections_.load();
    result.tunneled_connections = tunneled_connections_.load();
    result.failed_connections = failed_connections_.load();
    result.rewritten_responses = rewritten_responses_.load();
    result.rejected_connections = rejected_connections_.load();
    {
        std::lock_guard guard(workers_mutex_);
        result.active_connections = active_workers_;
    }
    std::lock_guard guard(diagnostics_mutex_);
    result.last_host = last_host_;
    result.last_error = last_error_;
    result.last_served_name = last_served_name_;
    result.last_served_host = last_served_host_;
    result.last_served_ms = last_served_ms_;
    result.name_requests.assign(name_requests_.begin(), name_requests_.end());
    result.recent_activity.assign(recent_activity_.begin(), recent_activity_.end());
    return result;
}

void ProxyServer::reset_diagnostics() {
    total_connections_.store(0);
    intercepted_connections_.store(0);
    tunneled_connections_.store(0);
    failed_connections_.store(0);
    rewritten_responses_.store(0);
    rejected_connections_.store(0);
    std::lock_guard guard(diagnostics_mutex_);
    last_host_.clear();
    last_error_.clear();
    recent_activity_.clear();
}

static std::string readable_path(const std::string& target) {
    std::string path = target.substr(0, target.find_first_of("?#"));
    std::string out;
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        const std::string segment = path.substr(start, end - start);
        const bool id_like = segment.size() >= 16 && std::all_of(segment.begin(), segment.end(), [](unsigned char c) {
            return std::isxdigit(c) != 0 || c == '-';
        });
        out += id_like ? "{id}" : segment;
        if (end < path.size()) out += '/';
        start = end + 1;
    }
    if (out.size() > 120) out.resize(120);
    return out;
}

void ProxyServer::note_served(const std::string& name, const std::string& host, const std::string& target, bool changed) {
    served_request_count_.fetch_add(1);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto ts = static_cast<std::uint64_t>(std::max<std::int64_t>(0, now));
    const std::string path = readable_path(target);
    {
        std::lock_guard guard(diagnostics_mutex_);
        last_served_name_ = name;
        last_served_host_ = host;
        last_served_ms_ = ts;
        name_requests_.push_front({ts, host, path, name, changed});
        while (name_requests_.size() > 30) name_requests_.pop_back();
    }
    app::log_line("INFO", "Name request from Rocket League: " + host + path + (changed ? " (name replaced)" : " (already current)"));
}

void ProxyServer::record_host(const std::string& host) {
    std::lock_guard guard(diagnostics_mutex_);
    last_host_ = host;
}
void ProxyServer::record_error(const std::string& error) {
    std::lock_guard guard(diagnostics_mutex_);
    last_error_ = error;
}
void ProxyServer::record_activity(const ProxyDiagnostics::Activity& activity) {
    std::lock_guard guard(diagnostics_mutex_);
    recent_activity_.push_front(activity);
    while (recent_activity_.size() > kMaxRecentActivity) recent_activity_.pop_back();
}

bool ProxyServer::test_local_connection(std::string& error) const {
    if (!running_.load()) {
        error = "Activate the proxy before testing its local listener.";
        return false;
    }
    const unsigned short port = port_.load();
    const std::string endpoint_text = std::string(kProxyHost) + ":" + std::to_string(port);
    SOCKET test_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (test_socket == INVALID_SOCKET) {
        error = "Could not create a local test socket (Winsock error " + std::to_string(WSAGetLastError()) + ").";
        return false;
    }
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(test_socket, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) == SOCKET_ERROR) {
        const int connect_error = WSAGetLastError();
        closesocket(test_socket);
        error = "Could not connect to " + endpoint_text + " (Winsock error " + std::to_string(connect_error) + ").";
        return false;
    }
    set_socket_timeouts(test_socket, 3000);
    SocketStream stream(test_socket);
    if (!stream.write_all("RLNAMESTUDIO-PROBE / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")) {
        const int send_error = WSAGetLastError();
        closesocket(test_socket);
        error = "Could not send the local proxy test (Winsock error " + std::to_string(send_error) + ").";
        return false;
    }
    std::array<char, 64> response{};
    const int response_length = recv(test_socket, response.data(), static_cast<int>(response.size()), 0);
    const int response_error = response_length == SOCKET_ERROR ? WSAGetLastError() : 0;
    shutdown(test_socket, SD_BOTH);
    closesocket(test_socket);
    if (response_length <= 0 || std::string_view(response.data(), static_cast<std::size_t>(response_length)).find("HTTP/1.1 200 OK") != 0) {
        error = response_length == SOCKET_ERROR
            ? "The local proxy test did not receive a response (Winsock error " + std::to_string(response_error) + ")."
            : "The local proxy returned an unexpected response to its health check.";
        return false;
    }
    error.clear();
    return true;
}

void ProxyServer::accept_loop() {
    while (running_.load()) {
        SOCKET listener = listener_.load();
        if (listener == INVALID_SOCKET) break;
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listener, &read_set);
        timeval timeout{0, 500000};
        const int ready = select(0, &read_set, nullptr, nullptr, &timeout);
        if (ready == 0) continue;
        if (ready == SOCKET_ERROR) { if (running_.load()) app::log_line("ERROR", "Listener select failed."); break; }
        SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (running_.load()) app::log_line("WARN", "Accept failed: " + std::to_string(WSAGetLastError()));
            continue;
        }
        if (!running_.load()) { closesocket(client); break; }
        set_nodelay(client);
        set_socket_timeouts(client, kClientIdleTimeoutMs);

        bool admitted = false;
        {
            std::lock_guard guard(workers_mutex_);
            if (active_workers_ < kMaxWorkers) { ++active_workers_; admitted = true; }
        }
        if (!admitted) {
            rejected_connections_.fetch_add(1);
            SocketStream(client).write_all("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            closesocket(client);
            continue;
        }
        track_socket(client);
        try {
            std::thread(&ProxyServer::handle_client, this, client).detach();
        } catch (const std::exception& e) {
            untrack_socket(client);
            closesocket(client);
            worker_finished();
            app::log_line("ERROR", std::string("Could not start a proxy worker: ") + e.what());
        }
    }
}

void ProxyServer::worker_finished() {
    std::lock_guard guard(workers_mutex_);
    --active_workers_;
    workers_cv_.notify_all();
}

void ProxyServer::handle_client(SOCKET client) {
    const auto started = std::chrono::steady_clock::now();
    total_connections_.fetch_add(1);
    std::string error;
    std::string host;
    std::string route = "HTTP";
    std::string note;
    bool ok = false;
    const DWORD client_pid = loopback_client_pid(client, port_.load());
    const std::wstring client_process = process_image_name(client_pid);
    const bool from_game = !client_process.empty() && _wcsicmp(client_process.c_str(), kInspectedProcess) == 0;
    // Which sites other programs visit is none of this app's business: never shown or logged.
    const auto is_private = [&] { return !from_game && !is_target_host(host); };

    SocketStream client_stream(client);
    Reader client_reader(client_stream);
    HttpHead first;
    if (!read_head(client_reader, first, false)) {
        error = client_reader.buffer().empty() ? std::string() : "Could not read the incoming proxy request.";
        ok = error.empty();
    } else if (first.method == "RLNAMESTUDIO-PROBE") {
        host = kProxyHost;
        route = "Local check";
        record_host("Local listener health check");
        ok = client_stream.write_all("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (first.method == "GET" && first.target.starts_with(kPacPath)) {
        const std::string script = pac_script();
        client_stream.write_all("HTTP/1.1 200 OK\r\nContent-Type: application/x-ns-proxy-autoconfig\r\nCache-Control: no-store\r\nContent-Length: " +
                                std::to_string(script.size()) + "\r\nConnection: close\r\n\r\n" + script);
        ok = true; // host stays empty, so this fetch is not recorded.
    } else if (first.method == "CONNECT") {
        route = "HTTPS tunnel";
        std::string port;
        if (!parse_authority(first.target, "443", host, port)) {
            error = "Malformed CONNECT host or port.";
            client_stream.write_all("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (is_self_destination(host, port, port_.load())) {
            error = "Refused a CONNECT addressed to the proxy itself.";
            client_stream.write_all("HTTP/1.1 508 Loop Detected\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else {
            if (!is_private()) record_host(host);
            bool inspect = false;
            if (is_target_host(host) && port == "443") {
                inspect = from_game;
                note = "Client: " + (client_process.empty() ? "unknown (pid " + std::to_string(client_pid) + ")" : app::wide_to_utf8(client_process));
                if (!inspect) route = "Epic passthrough";
            }
            if (inspect) {
                route = "HTTPS inspect";
                intercepted_connections_.fetch_add(1);
                if (!client_reader.buffer().empty()) {
                    error = "Client sent TLS data before the CONNECT reply; inspection needs a clean handshake.";
                } else if (!client_stream.write_all(kConnectEstablished)) {
                    error = "Could not reply to the CONNECT request.";
                } else {
                    ok = tls_intercept(*this, client, host, port, error);
                }
            } else {
                tunneled_connections_.fetch_add(1);
                ok = relay_tunnel(*this, client, std::move(client_reader.buffer()), host, port, error);
            }
        }
    } else {
        ok = relay_plain_http(*this, client, client_reader, first, host, error);
        if (!host.empty() && !is_private()) record_host(host);
    }

    const bool private_client = route != "Local check" && !host.empty() && is_private();
    if (private_client) {
        host = "Another app";
        if (!error.empty()) error = "A connection from another app could not be completed.";
    }

    // A failure caused by stop() shutting sockets down is not a connection error.
    if (!running_.load() && !ok) { ok = true; error.clear(); }
    if (!ok && !error.empty()) {
        failed_connections_.fetch_add(1);
        record_error(error);
        app::log_line("WARN", "Proxy connection ended: " + error);
    }
    untrack_socket(client);
    shutdown(client, SD_BOTH);
    closesocket(client);

    if (host.empty() && error.empty() && route == "HTTP") { worker_finished(); return; } // Empty probe/keep-alive open.
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (host.empty()) host = "Unknown host";
    if (error.size() > 180) error.resize(180);
    const auto ts = static_cast<std::uint64_t>(std::max<std::int64_t>(0, timestamp));
    const auto dur = static_cast<std::uint64_t>(std::max<std::int64_t>(0, elapsed));
    const char* result = ok ? "Completed" : "Failed";
    const std::string& detail = error.empty() ? note : error;
    record_activity({host, route, result, detail, ts, dur});
    // Successful pass-through tunnels belong to unrelated apps on this PC; keep them out of
    // network.log so the file tracks what the app actually inspects or fails on.
    if (!private_client && (!ok || route != "HTTPS tunnel")) app::log_network_activity(ts, host, route, result, dur, detail);
    worker_finished();
}

void ProxyServer::stop() {
    const bool was_running = running_.exchange(false);
    SOCKET listener = listener_.exchange(INVALID_SOCKET);
    if (listener != INVALID_SOCKET) { shutdown(listener, SD_BOTH); closesocket(listener); }
    if (accept_thread_.joinable()) accept_thread_.join();

    // Shut every live socket down so blocked reads return, then wait for workers. Sweep
    // repeatedly: a worker may open an upstream socket after the first sweep.
    {
        std::unique_lock lock(workers_mutex_);
        while (active_workers_ > 0) {
            lock.unlock();
            {
                std::lock_guard guard(sockets_mutex_);
                for (SOCKET s : live_sockets_) {
                    shutdown(s, SD_BOTH);
                    // shutdown() does not abort a send() blocked on a client that stopped reading.
                    CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
                }
            }
            lock.lock();
            workers_cv_.wait_for(lock, std::chrono::milliseconds(250), [this] { return active_workers_ == 0; });
        }
    }
    {
        std::lock_guard guard(leaf_mutex_);
        leaf_contexts_.clear();
    }
    upstream_ctx_.reset();
    if (winsock_started_.exchange(false)) WSACleanup();
    if (was_running) app::log_line("INFO", "Native C++ proxy stopped.");
}
