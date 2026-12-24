#pragma once
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <string>
#include <openssl/types.h>

class CertificateManager {
public:
    CertificateManager();
    ~CertificateManager();
    CertificateManager(const CertificateManager&) = delete;
    CertificateManager& operator=(const CertificateManager&) = delete;

    bool is_available() const { return ca_cert_ && ca_key_; }
    bool is_installed() const;
    // True when the CA carries the name constraints that limit it to Epic's domains.
    bool is_restricted() const;
    // Replaces the CA on disk with a new restricted one. Remove the old one from Windows first.
    bool regenerate(std::string& error);
    bool install_for_current_user(std::string& error);
    bool remove_for_current_user(std::string& error);
    bool make_leaf_pem(const std::string& host, std::string& cert_pem, std::string& key_pem, std::string& error);
    bool add_windows_trust_to_store(X509_STORE* store, std::string& error) const;
    std::string thumbprint_hex() const;

private:
    bool load_or_create(std::string& error);
    bool create_new(std::string& error);
    bool parse_bundle(const std::string& pem, std::string& error);
    bool save_bundle(const std::string& pem, std::string& error) const;
    void adopt(EVP_PKEY* key, X509* cert);
    std::filesystem::path bundle_path_;        // Encrypted for this Windows account.
    std::filesystem::path legacy_bundle_path_; // Plain text, written by versions before 2.3.
    EVP_PKEY* ca_key_ = nullptr;
    X509* ca_cert_ = nullptr;
    std::mutex leaf_cache_mutex_;
    std::unordered_map<std::string, std::pair<std::string, std::string>> leaf_cache_;
};
