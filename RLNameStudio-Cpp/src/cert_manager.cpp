#include "cert_manager.h"
#include "app_util.h"

#include <windows.h>
#include <wincrypt.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <memory>
#include <vector>
#include <sstream>
#include <iomanip>
#include <openssl/bn.h>
#include <algorithm>
#include <fstream>
#include <iterator>

#pragma comment(lib, "crypt32.lib")

namespace {
// Limits the CA to the hosts in proxy_server.cpp's is_target_host(), so a leaked key cannot be
// used against other websites. Left non-critical: verifiers that know the extension enforce it
// either way, while a TLS library that does not would reject a critical one outright.
constexpr char kCaNameConstraints[] =
    "permitted;DNS:api.epicgames.dev,permitted;DNS:epicgames.com,"
    "excluded;IP:0.0.0.0/0.0.0.0,excluded;IP:0:0:0:0:0:0:0:0/0:0:0:0:0:0:0:0";

struct BioFree { void operator()(BIO* p) const { BIO_free(p); } };
struct X509Free { void operator()(X509* p) const { X509_free(p); } };
struct PkeyFree { void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); } };
struct ExtFree { void operator()(X509_EXTENSION* p) const { X509_EXTENSION_free(p); } };
using BioPtr = std::unique_ptr<BIO, BioFree>;
using X509Ptr = std::unique_ptr<X509, X509Free>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyFree>;
using ExtPtr = std::unique_ptr<X509_EXTENSION, ExtFree>;

std::string openssl_error() {
    unsigned long code = ERR_get_error();
    if (!code) return "OpenSSL did not provide additional detail.";
    char buf[256]{};
    ERR_error_string_n(code, buf, sizeof(buf));
    return buf;
}

bool add_extension(X509* cert, X509* issuer, int nid, const char* value, std::string& error) {
    X509V3_CTX ctx{};
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    ExtPtr ext(X509V3_EXT_conf_nid(nullptr, &ctx, nid, const_cast<char*>(value)));
    if (!ext || X509_add_ext(cert, ext.get(), -1) != 1) {
        error = "Could not create certificate extension: " + openssl_error();
        return false;
    }
    return true;
}

PkeyPtr generate_rsa_key() {
    EVP_PKEY_CTX* raw = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!raw) return {};
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(raw, EVP_PKEY_CTX_free);
    if (EVP_PKEY_keygen_init(ctx.get()) <= 0 || EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), 2048) <= 0) return {};
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_keygen(ctx.get(), &key) <= 0) return {};
    return PkeyPtr(key);
}


// Ties the CA bundle to this Windows account, so a copied file cannot be used elsewhere.
bool protect_bytes(const std::string& plain, std::string& sealed) {
    DATA_BLOB in{static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"RL Name Studio CA", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    sealed.assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return true;
}

bool unprotect_bytes(const std::string& sealed, std::string& plain) {
    DATA_BLOB in{static_cast<DWORD>(sealed.size()), reinterpret_cast<BYTE*>(const_cast<char*>(sealed.data()))};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    plain.assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

bool read_file(const std::filesystem::path& path, std::string& data) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

bool same_thumbprint(PCCERT_CONTEXT context, const std::vector<unsigned char>& wanted) {
    DWORD size = 0;
    if (!CertGetCertificateContextProperty(context, CERT_SHA1_HASH_PROP_ID, nullptr, &size) || size != wanted.size()) return false;
    std::vector<unsigned char> got(size);
    if (!CertGetCertificateContextProperty(context, CERT_SHA1_HASH_PROP_ID, got.data(), &size)) return false;
    return got == wanted;
}

bool calculate_sha1(X509* cert, std::vector<unsigned char>& digest) {
    digest.assign(EVP_MAX_MD_SIZE, 0);
    unsigned int size = 0;
    if (X509_digest(cert, EVP_sha1(), digest.data(), &size) != 1) return false;
    digest.resize(size);
    return true;
}
}

CertificateManager::CertificateManager() : bundle_path_(app::app_dir() / L"ca_bundle.dat"),
      legacy_bundle_path_(app::app_dir() / L"ca_bundle.pem") {
    std::string error;
    if (!load_or_create(error)) app::log_line("ERROR", "Certificate initialization failed: " + error);
}
CertificateManager::~CertificateManager() {
    if (ca_key_) EVP_PKEY_free(ca_key_);
    if (ca_cert_) X509_free(ca_cert_);
}

bool CertificateManager::load_or_create(std::string& error) {
    std::error_code ec;
    if (std::filesystem::exists(bundle_path_, ec)) {
        std::string sealed, pem;
        if (!read_file(bundle_path_, sealed)) { error = "Cannot read the CA bundle."; return false; }
        if (unprotect_bytes(sealed, pem)) {
            const bool ok = parse_bundle(pem, error);
            SecureZeroMemory(pem.data(), pem.size());
            return ok;
        }
        // Copied from another account or PC, or Windows lost the key. It can never be read again.
        auto unreadable = bundle_path_;
        unreadable += L".unreadable";
        if (!MoveFileExW(bundle_path_.c_str(), unreadable.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            error = "The CA bundle belongs to another Windows account and could not be set aside.";
            return false;
        }
        app::log_line("WARN", "The CA bundle could not be decrypted by this Windows account; creating a new one.");
        return create_new(error);
    }
    if (std::filesystem::exists(legacy_bundle_path_, ec)) {
        // Earlier versions kept the private key as plain text. Seal it, then remove that file
        // only after the sealed copy has been read back.
        std::string pem, sealed, check;
        if (!read_file(legacy_bundle_path_, pem)) { error = "Cannot read the CA bundle."; return false; }
        if (!parse_bundle(pem, error)) return false;
        std::string save_error;
        if (save_bundle(pem, save_error) && read_file(bundle_path_, sealed) && unprotect_bytes(sealed, check) && check == pem) {
            if (DeleteFileW(legacy_bundle_path_.c_str())) app::log_line("INFO", "Encrypted the local CA key for this Windows account.");
            else app::log_line("WARN", "The CA key was encrypted, but the old plain-text file could not be deleted.");
        } else {
            DeleteFileW(bundle_path_.c_str());
            app::log_line("WARN", "The CA key could not be encrypted, so the existing file is still used. " + save_error);
        }
        SecureZeroMemory(pem.data(), pem.size());
        SecureZeroMemory(check.data(), check.size());
        return true;
    }
    return create_new(error);
}

bool CertificateManager::parse_bundle(const std::string& pem, std::string& error) {
    BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
    if (!bio) { error = "Cannot open the CA bundle: " + openssl_error(); return false; }
    PkeyPtr key(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
    if (!key) { error = "The CA private key could not be loaded: " + openssl_error(); return false; }
    X509Ptr cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
    if (!cert) { error = "The CA certificate could not be loaded: " + openssl_error(); return false; }
    if (X509_check_private_key(cert.get(), key.get()) != 1) { error = "The CA certificate and private key do not match."; return false; }
    adopt(key.release(), cert.release());
    return true;
}

bool CertificateManager::save_bundle(const std::string& pem, std::string& error) const {
    std::string sealed;
    if (!protect_bytes(pem, sealed)) {
        error = "Windows could not encrypt the CA bundle (error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    auto temp = bundle_path_;
    temp += L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out.write(sealed.data(), static_cast<std::streamsize>(sealed.size())) || !out.flush()) {
            error = "Could not write the CA bundle.";
            return false;
        }
    }
    if (!MoveFileExW(temp.c_str(), bundle_path_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = "Could not save the CA bundle (error " + std::to_string(GetLastError()) + ").";
        DeleteFileW(temp.c_str());
        return false;
    }
    return true;
}

void CertificateManager::adopt(EVP_PKEY* key, X509* cert) {
    if (ca_key_) EVP_PKEY_free(ca_key_);
    if (ca_cert_) X509_free(ca_cert_);
    ca_key_ = key;
    ca_cert_ = cert;
    std::lock_guard cache_guard(leaf_cache_mutex_);
    leaf_cache_.clear(); // Signed by the previous CA.
}

bool CertificateManager::is_restricted() const {
    return ca_cert_ && X509_get_ext_by_NID(ca_cert_, NID_name_constraints, -1) >= 0;
}

bool CertificateManager::regenerate(std::string& error) {
    if (is_installed()) { error = "Remove the installed certificate before replacing it."; return false; }
    return create_new(error);
}

bool CertificateManager::create_new(std::string& error) {
    PkeyPtr key = generate_rsa_key();
    if (!key) { error = "Could not generate the CA private key: " + openssl_error(); return false; }
    X509Ptr cert(X509_new());
    if (!cert) { error = "Could not allocate the CA certificate."; return false; }
    X509_set_version(cert.get(), 2);
    // Random: a replaced CA must not share its issuer and serial number with the old one.
    unsigned char ca_serial[8]{};
    if (RAND_bytes(ca_serial, sizeof(ca_serial)) != 1) { error = "Could not generate the CA serial number."; return false; }
    ca_serial[0] = static_cast<unsigned char>((ca_serial[0] & 0x7F) | 0x40);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> ca_serial_bn(BN_bin2bn(ca_serial, (int)sizeof(ca_serial), nullptr), BN_free);
    if (!ca_serial_bn || !BN_to_ASN1_INTEGER(ca_serial_bn.get(), X509_get_serialNumber(cert.get()))) { error = "Could not set the CA serial number."; return false; }
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60 * 60);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 60L * 60 * 24 * 365 * 5);
    X509_set_pubkey(cert.get(), key.get());
    X509_NAME* subject = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(subject, "C", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("US"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(subject, "O", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("RL Name Studio C++"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("RL Name Studio C++ Root CA"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), subject);
    if (!add_extension(cert.get(), cert.get(), NID_basic_constraints, "critical,CA:TRUE,pathlen:0", error) ||
        !add_extension(cert.get(), cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign", error) ||
        !add_extension(cert.get(), cert.get(), NID_ext_key_usage, "serverAuth", error) ||
        !add_extension(cert.get(), cert.get(), NID_name_constraints, kCaNameConstraints, error) ||
        !add_extension(cert.get(), cert.get(), NID_subject_key_identifier, "hash", error)) return false;
    if (X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) { error = "Could not sign the CA certificate: " + openssl_error(); return false; }

    BioPtr out(BIO_new(BIO_s_mem()));
    if (!out || PEM_write_bio_PrivateKey(out.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1 ||
        PEM_write_bio_X509(out.get(), cert.get()) != 1) {
        error = "Could not serialize the new CA bundle: " + openssl_error();
        return false;
    }
    char* data = nullptr;
    const long size = BIO_get_mem_data(out.get(), &data);
    std::string pem(data, static_cast<std::size_t>(size));
    SecureZeroMemory(data, static_cast<std::size_t>(size));
    const bool saved = save_bundle(pem, error);
    SecureZeroMemory(pem.data(), pem.size());
    if (!saved) return false;
    adopt(key.release(), cert.release());
    app::log_line("INFO", "Created the app-specific local CA. It has not been installed in Windows trust.");
    return true;
}

bool CertificateManager::is_installed() const {
    if (!ca_cert_) return false;
    std::vector<unsigned char> wanted;
    if (!calculate_sha1(ca_cert_, wanted)) return false;
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"ROOT");
    if (!store) return false;
    bool found = false;
    PCCERT_CONTEXT ctx = nullptr;
    while ((ctx = CertEnumCertificatesInStore(store, ctx)) != nullptr) {
        if (same_thumbprint(ctx, wanted)) { found = true; break; }
    }
    if (ctx) CertFreeCertificateContext(ctx);
    CertCloseStore(store, 0);
    return found;
}

bool CertificateManager::install_for_current_user(std::string& error) {
    if (!ca_cert_) { error = "The local CA could not be loaded. Check the application log."; return false; }
    if (is_installed()) { error = "This app's certificate is already installed for the current Windows user."; return true; }
    int len = i2d_X509(ca_cert_, nullptr);
    if (len <= 0) { error = "Could not encode the CA certificate: " + openssl_error(); return false; }
    std::vector<unsigned char> der((size_t)len);
    unsigned char* cursor = der.data();
    i2d_X509(ca_cert_, &cursor);
    PCCERT_CONTEXT cert = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der.data(), (DWORD)der.size());
    if (!cert) { error = "Windows could not parse the CA certificate (error " + std::to_string(GetLastError()) + ")."; return false; }
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"ROOT");
    if (!store) { CertFreeCertificateContext(cert); error = "Could not open the Current User root certificate store (error " + std::to_string(GetLastError()) + ")."; return false; }
    BOOL ok = CertAddCertificateContextToStore(store, cert, CERT_STORE_ADD_NEW, nullptr);
    DWORD code = GetLastError();
    CertCloseStore(store, 0);
    CertFreeCertificateContext(cert);
    if (!ok) { error = "Could not install the CA certificate (error " + std::to_string(code) + ")."; return false; }
    app::log_line("WARN", "Installed app-specific CA certificate in Current User\\ROOT after explicit user confirmation.");
    error.clear();
    return true;
}

bool CertificateManager::remove_for_current_user(std::string& error) {
    if (!ca_cert_) { error = "The local CA could not be loaded."; return false; }
    std::vector<unsigned char> wanted;
    if (!calculate_sha1(ca_cert_, wanted)) { error = "Could not calculate the CA thumbprint."; return false; }
    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"ROOT");
    if (!store) { error = "Could not open the Current User root certificate store."; return false; }
    bool removed = false;
    PCCERT_CONTEXT ctx = nullptr;
    while ((ctx = CertEnumCertificatesInStore(store, ctx)) != nullptr) {
        if (same_thumbprint(ctx, wanted)) {
            PCCERT_CONTEXT to_delete = CertDuplicateCertificateContext(ctx);
            CertFreeCertificateContext(ctx);
            ctx = nullptr;
            removed = CertDeleteCertificateFromStore(to_delete) == TRUE;
            break;
        }
    }
    if (ctx) CertFreeCertificateContext(ctx);
    CertCloseStore(store, 0);
    if (!removed) { error = "The exact RL Name Studio C++ certificate was not found, or Windows refused to remove it."; return false; }
    app::log_line("INFO", "Removed this app's exact CA certificate from Current User\\ROOT.");
    error.clear();
    return true;
}

std::string CertificateManager::thumbprint_hex() const {
    if (!ca_cert_) return {};
    std::vector<unsigned char> digest;
    if (!calculate_sha1(ca_cert_, digest)) return {};
    std::ostringstream out;
    out << std::uppercase << std::hex << std::setfill('0');
    for (auto byte : digest) out << std::setw(2) << (unsigned int)byte;
    return out.str();
}

bool CertificateManager::make_leaf_pem(const std::string& host, std::string& cert_pem, std::string& key_pem, std::string& error) {
    if (!ca_cert_ || !ca_key_) { error = "The local CA is unavailable."; return false; }
    std::lock_guard cache_guard(leaf_cache_mutex_);
    if (const auto found = leaf_cache_.find(host); found != leaf_cache_.end()) {
        cert_pem = found->second.first;
        key_pem = found->second.second;
        error.clear();
        return true;
    }
    PkeyPtr key = generate_rsa_key();
    if (!key) { error = "Could not generate a session certificate key: " + openssl_error(); return false; }
    X509Ptr cert(X509_new());
    if (!cert) { error = "Could not allocate a session certificate."; return false; }
    X509_set_version(cert.get(), 2);
    unsigned char random_serial[8]{};
    if (RAND_bytes(random_serial, sizeof(random_serial)) != 1) { error = "Could not generate a certificate serial number."; return false; }
    std::unique_ptr<BIGNUM, decltype(&BN_free)> serial_bn(BN_bin2bn(random_serial, (int)sizeof(random_serial), nullptr), BN_free);
    if (!serial_bn) { error = "Could not build a certificate serial number."; return false; }
    if (BN_is_zero(serial_bn.get())) BN_set_word(serial_bn.get(), 2);
    std::unique_ptr<ASN1_INTEGER, decltype(&ASN1_INTEGER_free)> serial( BN_to_ASN1_INTEGER(serial_bn.get(), nullptr), ASN1_INTEGER_free);
    if (!serial || X509_set_serialNumber(cert.get(), serial.get()) != 1) { error = "Could not set the certificate serial number."; return false; }
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 60L * 60 * 24 * 7);
    X509_set_pubkey(cert.get(), key.get());
    X509_NAME* subject = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8, reinterpret_cast<const unsigned char*>(host.c_str()), -1, -1, 0);
    X509_set_issuer_name(cert.get(), X509_get_subject_name(ca_cert_));
    if (!add_extension(cert.get(), ca_cert_, NID_basic_constraints, "critical,CA:FALSE", error) ||
        !add_extension(cert.get(), ca_cert_, NID_key_usage, "critical,digitalSignature,keyEncipherment", error) ||
        !add_extension(cert.get(), ca_cert_, NID_ext_key_usage, "serverAuth", error) ||
        !add_extension(cert.get(), ca_cert_, NID_subject_key_identifier, "hash", error)) return false;
    std::string san = "DNS:" + host;
    if (!add_extension(cert.get(), ca_cert_, NID_subject_alt_name, san.c_str(), error)) return false;
    if (X509_sign(cert.get(), ca_key_, EVP_sha256()) <= 0) { error = "Could not sign a session certificate: " + openssl_error(); return false; }

    BioPtr cert_bio(BIO_new(BIO_s_mem()));
    BioPtr key_bio(BIO_new(BIO_s_mem()));
    if (!cert_bio || !key_bio || PEM_write_bio_X509(cert_bio.get(), cert.get()) != 1 || PEM_write_bio_PrivateKey(key_bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        error = "Could not serialize a session certificate: " + openssl_error(); return false;
    }
    char* data = nullptr; long size = BIO_get_mem_data(cert_bio.get(), &data);
    cert_pem.assign(data, (size_t)size);
    data = nullptr; size = BIO_get_mem_data(key_bio.get(), &data);
    key_pem.assign(data, (size_t)size);
    leaf_cache_.emplace(host, std::make_pair(cert_pem, key_pem));
    error.clear();
    return true;
}

bool CertificateManager::add_windows_trust_to_store(X509_STORE* store, std::string& error) const {
    if (!store) { error = "OpenSSL's upstream certificate store is unavailable."; return false; }
    const wchar_t* stores[] = {L"ROOT", L"CA"};
    const DWORD locations[] = {CERT_SYSTEM_STORE_CURRENT_USER, CERT_SYSTEM_STORE_LOCAL_MACHINE};
    size_t added = 0;
    for (DWORD location : locations) {
        for (const wchar_t* name : stores) {
            HCERTSTORE cert_store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, location, name);
            if (!cert_store) continue;
            PCCERT_CONTEXT ctx = nullptr;
            while ((ctx = CertEnumCertificatesInStore(cert_store, ctx)) != nullptr) {
                const unsigned char* cursor = ctx->pbCertEncoded;
                X509* x = d2i_X509(nullptr, &cursor, (long)ctx->cbCertEncoded);
                if (x) {
                    if (X509_STORE_add_cert(store, x) == 1) ++added;
                    else ERR_clear_error(); // Duplicate certificates are expected across stores.
                    X509_free(x);
                }
            }
            if (ctx) CertFreeCertificateContext(ctx);
            CertCloseStore(cert_store, 0);
        }
    }
    if (added == 0) {
        error = "Could not load Windows ROOT/CA certificates into OpenSSL. The upstream connection will not be allowed to skip verification.";
        return false;
    }
    error.clear();
    return true;
}
