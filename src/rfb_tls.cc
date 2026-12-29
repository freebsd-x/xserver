// Remote Desktop's certificate (xserver/rfb_tls.h).
//
// MIT License, (c) 2026 The FreeBSD-X Project.
#include "xserver/rfb_tls.h"

#include <cstdio>
#include <fcntl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <stdlib.h>
#include <unistd.h>

namespace fbx::xserver::rfb {

namespace {

// A new key and a certificate of it, in one file only its owner reads. False: not written.
bool create(const std::string& path) noexcept {
    EVP_PKEY* key = EVP_EC_gen("P-256");
    X509* cert = X509_new();
    bool made = false;
    if (key && cert) {
        X509_set_version(cert, 2);
        ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert), (static_cast<uint64_t>(arc4random()) << 31 | arc4random()) | 1);
        X509_gmtime_adj(X509_getm_notBefore(cert), -24 * 3600);            // (a viewer's clock may be behind)
        X509_gmtime_adj(X509_getm_notAfter(cert), 10L * 365 * 24 * 3600);
        X509_set_pubkey(cert, key);
        X509_NAME* name = X509_get_subject_name(cert);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("FreeBSD-X Remote Desktop"), -1, -1, 0);
        X509_set_issuer_name(cert, name);
        made = X509_sign(cert, key, EVP_sha256()) > 0;
    }
    if (made) {
        made = false;
        const std::string tmp = path + ".new";
        (void)::unlink(tmp.c_str());
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (std::FILE* f = fd >= 0 ? ::fdopen(fd, "w") : nullptr) {
            const bool written = PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr) == 1 && PEM_write_X509(f, cert) == 1;
            made = (std::fclose(f) == 0) && written && ::rename(tmp.c_str(), path.c_str()) == 0;
            if (!made) (void)::unlink(tmp.c_str());
        } else if (fd >= 0) {
            ::close(fd);
        }
    }
    X509_free(cert);
    EVP_PKEY_free(key);
    return made;
}

bool load(SSL_CTX* ctx, const std::string& path) noexcept {
    const bool loaded = SSL_CTX_use_certificate_chain_file(ctx, path.c_str()) == 1 && SSL_CTX_use_PrivateKey_file(ctx, path.c_str(), SSL_FILETYPE_PEM) == 1 &&
                        SSL_CTX_check_private_key(ctx) == 1;
    // (One that has run out is made again: a viewer refuses it anyway.)
    const X509* cert = loaded ? SSL_CTX_get0_certificate(ctx) : nullptr;
    const bool good = cert && X509_cmp_current_time(X509_get0_notAfter(cert)) > 0;
    ERR_clear_error();
    return good;
}

}  // namespace

ssl_ctx_st* serverContext(const std::string& path, std::string& fingerprint) noexcept {
    try {
        SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
        if (!ctx) return nullptr;
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        if (!load(ctx, path) && !(create(path) && load(ctx, path))) {
            SSL_CTX_free(ctx);
            return nullptr;
        }
        unsigned char sum[EVP_MAX_MD_SIZE];
        unsigned int count = 0;
        fingerprint.clear();
        if (X509_digest(SSL_CTX_get0_certificate(ctx), EVP_sha256(), sum, &count) == 1)
            for (unsigned int i = 0; i < count; ++i) {
                char two[4];
                std::snprintf(two, sizeof(two), i ? ":%02X" : "%02X", sum[i]);
                fingerprint += two;
            }
        return ctx;
    } catch (...) {
        return nullptr;
    }
}

}  // namespace fbx::xserver::rfb
