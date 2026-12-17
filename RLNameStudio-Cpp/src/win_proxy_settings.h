#pragma once
#include <string>

class WindowsProxySettings {
public:
    bool has_recovery_snapshot() const;
    // The user's own enabled "host:port" proxy, or empty when there is none to preserve.
    std::string own_proxy() const;
    bool activate(unsigned short port, std::string& error);
    bool restore(std::string& error);
    bool recover_stale_snapshot(std::string& error);
};
