/* Memory-BIO TLS for RDP, over AWS-LC.
 *
 * RDP needs three things `tls.awslc` deliberately refuses: TLS 1.2 (Windows Server 2012-2019),
 * self-signed server certificates, and the peer's public key (CredSSP binds to it). So the chain
 * is NOT verified on its own. The caller must compare the SHA-256 fingerprint against its pin store,
 * or ask `rt_vouched`, before sending credentials. */
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/mem.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

enum { RT_ERR = -1, RT_CLOSED = -2, RT_SPACE = -3, RT_VERSION = -4 };

typedef struct rt_conn {
    SSL_CTX *ctx;
    SSL *ssl;
    BIO *in;  /* owned by ssl */
    BIO *out; /* owned by ssl */
    int server;
} rt_conn;

static int accept_any(int ok, X509_STORE_CTX *x) { (void)ok; (void)x; return 1; }

void rt_free(rt_conn *c) {
    if (!c) return;
    SSL_free(c->ssl);
    SSL_CTX_free(c->ctx);
    free(c);
}

static rt_conn *conn_new(int server) {
    ERR_clear_error();
    rt_conn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->server = server;
    c->ctx = SSL_CTX_new(TLS_method());
    if (!c->ctx || !SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION)) { rt_free(c); return NULL; }
    SSL_CTX_set_session_cache_mode(c->ctx, SSL_SESS_CACHE_OFF);
    return c;
}

static rt_conn *conn_start(rt_conn *c) {
    c->ssl = SSL_new(c->ctx);
    BIO *in = BIO_new(BIO_s_mem()), *out = BIO_new(BIO_s_mem());
    if (!c->ssl || !in || !out) { BIO_free(in); BIO_free(out); rt_free(c); return NULL; }
    BIO_set_mem_eof_return(in, -1);
    BIO_set_mem_eof_return(out, -1);
    SSL_set_bio(c->ssl, in, out);
    c->in = in;
    c->out = out;
    SSL_set_mode(c->ssl, SSL_MODE_AUTO_RETRY);
    if (c->server) SSL_set_accept_state(c->ssl); else SSL_set_connect_state(c->ssl);
    return c;
}

/* Windows marks the certificate that it makes for Remote Desktop as not for signing. In TLS 1.3 the server always
 * signs with it, which this library refuses then, so 1.3 is only for servers that want nothing else. */
rt_conn *rt_client(const uint8_t *host, size_t n, bool newest) {
    rt_conn *c = conn_new(0);
    if (!c) return NULL;
    if (!newest && !SSL_CTX_set_max_proto_version(c->ctx, TLS1_2_VERSION)) { rt_free(c); return NULL; }
    SSL_CTX_set_verify(c->ctx, SSL_VERIFY_PEER, accept_any);
    if (!(c = conn_start(c))) return NULL;
    SSL_set_enforce_rsa_key_usage(c->ssl, 0);
    if (n > 0 && n < 256) {
        char name[256];
        memcpy(name, host, n);
        name[n] = 0;
        SSL_set_tlsext_host_name(c->ssl, name);
        ERR_clear_error();
    }
    return c;
}

rt_conn *rt_server(const uint8_t *cert, size_t cn, const uint8_t *key, size_t kn) {
    if (cn > INT_MAX || kn > INT_MAX) return NULL;
    rt_conn *c = conn_new(1);
    if (!c) return NULL;
    BIO *cb = BIO_new_mem_buf(cert, (int)cn), *kb = BIO_new_mem_buf(key, (int)kn);
    X509 *x = cb ? PEM_read_bio_X509(cb, NULL, NULL, NULL) : NULL;
    EVP_PKEY *k = kb ? PEM_read_bio_PrivateKey(kb, NULL, NULL, NULL) : NULL;
    int ok = x && k && SSL_CTX_use_certificate(c->ctx, x) == 1 && SSL_CTX_use_PrivateKey(c->ctx, k) == 1 &&
             SSL_CTX_check_private_key(c->ctx) == 1;
    X509_free(x);
    EVP_PKEY_free(k);
    BIO_free(cb);
    BIO_free(kb);
    if (!ok) { rt_free(c); return NULL; }
    return conn_start(c);
}

int32_t rt_feed(rt_conn *c, const uint8_t *p, size_t n) {
    if (n == 0) return 0;
    if (n > INT_MAX) return RT_ERR;
    return BIO_write(c->in, p, (int)n) == (int)n ? 0 : RT_ERR;
}

/* 1 = established, 0 = needs peer bytes, <0 = failed. Drain `rt_drain` after every call. */
int32_t rt_handshake(rt_conn *c) {
    ERR_clear_error();
    int r = SSL_do_handshake(c->ssl);
    if (r == 1) return 1;
    int e = SSL_get_error(c->ssl, r);
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return 0;
    return ERR_GET_REASON(ERR_peek_last_error()) == SSL_R_TLSV1_ALERT_PROTOCOL_VERSION ? RT_VERSION : RT_ERR;
}

int64_t rt_read(rt_conn *c, uint8_t *p, size_t n) {
    ERR_clear_error();
    size_t got = 0;
    while (got < n) {
        size_t want = n - got > INT_MAX ? INT_MAX : n - got;
        int r = SSL_read(c->ssl, p + got, (int)want);
        if (r > 0) { got += (size_t)r; continue; }
        if (got) break; /* report the error on the next call */
        int e = SSL_get_error(c->ssl, r);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return 0;
        return e == SSL_ERROR_ZERO_RETURN ? RT_CLOSED : RT_ERR;
    }
    return (int64_t)got;
}

int32_t rt_write(rt_conn *c, const uint8_t *p, size_t n) {
    ERR_clear_error();
    while (n) {
        int want = n > 1 << 20 ? 1 << 20 : (int)n;
        int r = SSL_write(c->ssl, p, want);
        if (r <= 0) return RT_ERR;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

uint64_t rt_pending(rt_conn *c) { return BIO_ctrl_pending(c->out); }

uint64_t rt_drain(rt_conn *c, uint8_t *p, size_t n) {
    if (n == 0) return 0;
    int r = BIO_read(c->out, p, n > INT_MAX ? INT_MAX : (int)n);
    return r > 0 ? (uint64_t)r : 0;
}

/* subjectPublicKey (the BIT STRING's contents) of the server's certificate, on either side. */
int64_t rt_server_key(rt_conn *c, uint8_t *p, size_t n) {
    X509 *x = c->server ? SSL_get_certificate(c->ssl) : SSL_get_peer_certificate(c->ssl);
    if (!x) return RT_ERR;
    const ASN1_BIT_STRING *b = X509_get0_pubkey_bitstr(x);
    int64_t r = RT_ERR;
    if (b) {
        int len = ASN1_STRING_length(b);
        if ((size_t)len > n) r = RT_SPACE;
        else { memcpy(p, ASN1_STRING_get0_data(b), (size_t)len); r = len; }
    }
    if (!c->server) X509_free(x);
    return r;
}

int32_t rt_peer_fingerprint(rt_conn *c, uint8_t *p, size_t n) {
    if (n < 32) return RT_SPACE;
    X509 *x = SSL_get_peer_certificate(c->ssl);
    if (!x) return RT_ERR;
    unsigned len = 32;
    int ok = X509_digest(x, EVP_sha256(), p, &len);
    X509_free(x);
    return ok ? 0 : RT_ERR;
}

/* The hash that stands for the server's certificate in a login (RFC 5929, 4.1), at most 64 bytes. */
int64_t rt_binding_hash(rt_conn *c, uint8_t *p, size_t n) {
    X509 *x = SSL_get_peer_certificate(c->ssl);
    if (!x) return RT_ERR;
    int digest = NID_undef, key = NID_undef;
    OBJ_find_sigid_algs(X509_get_signature_nid(x), &digest, &key);
    const EVP_MD *md = digest == NID_sha384 ? EVP_sha384() : digest == NID_sha512 ? EVP_sha512() : EVP_sha256();
    unsigned len = (unsigned)EVP_MD_size(md);
    int64_t r = n < len ? RT_SPACE : X509_digest(x, md, p, &len) ? (int64_t)len : RT_ERR;
    X509_free(x);
    return r;
}

/* Where systems keep the certificates of the authorities they trust. */
static const char *const AUTHORITIES[] = {
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", /* Fedora */
    "/etc/ssl/certs/ca-certificates.crt",                /* Debian, Arch */
    "/etc/ssl/ca-bundle.pem",                            /* SUSE */
    "/etc/ssl/cert.pem",                                 /* Alpine, BSD, macOS */
};

/* Whether an authority that this computer trusts vouches that the server is `host`. */
int32_t rt_vouched(rt_conn *c, const uint8_t *host, size_t hn) {
    char name[256];
    if (hn == 0 || hn >= sizeof name || memchr(host, 0, hn)) return 0;
    memcpy(name, host, hn);
    name[hn] = 0;
    X509 *x = SSL_get_peer_certificate(c->ssl);
    X509_STORE *store = X509_STORE_new();
    X509_STORE_CTX *v = X509_STORE_CTX_new();
    const char *own = getenv("SSL_CERT_FILE");
    int ok = 0, loaded = own && store && X509_STORE_load_locations(store, own, NULL) == 1;
    for (size_t i = 0; store && !loaded && i < sizeof AUTHORITIES / sizeof *AUTHORITIES; i++)
        loaded = X509_STORE_load_locations(store, AUTHORITIES[i], NULL) == 1;
    if (x && v && loaded && X509_STORE_CTX_init(v, store, x, SSL_get_peer_cert_chain(c->ssl)) == 1 &&
        X509_STORE_CTX_set_default(v, "ssl_server") == 1) {
        X509_VERIFY_PARAM *param = X509_STORE_CTX_get0_param(v);
        if (X509_VERIFY_PARAM_set1_ip_asc(param, name) == 1 || X509_VERIFY_PARAM_set1_host(param, name, hn) == 1)
            ok = X509_verify_cert(v) == 1;
    }
    ERR_clear_error();
    X509_STORE_CTX_free(v);
    X509_STORE_free(store);
    X509_free(x);
    return ok;
}

static int64_t bio_take(BIO *b, uint8_t *p, size_t n) {
    size_t len = BIO_ctrl_pending(b);
    if (len > n) return RT_SPACE;
    return BIO_read(b, p, (int)len) == (int)len ? (int64_t)len : RT_ERR;
}

/* Self-signed RSA-2048 certificate, 10 years. Old Windows clients refuse EC here. */
int32_t rt_selfsigned(const uint8_t *cn, size_t cnn, uint8_t *cert, size_t certn, uint8_t *key, size_t keyn,
                      uint64_t *cert_len, uint64_t *key_len) {
    int32_t rc = RT_ERR;
    RSA *rsa = RSA_new();
    BIGNUM *e = BN_new();
    EVP_PKEY *pk = EVP_PKEY_new();
    X509 *x = X509_new();
    BIO *cb = BIO_new(BIO_s_mem()), *kb = BIO_new(BIO_s_mem());
    uint64_t serial;
    if (!rsa || !e || !pk || !x || !cb || !kb || cnn > 64) goto done;
    if (!BN_set_word(e, RSA_F4) || !RSA_generate_key_ex(rsa, 2048, e, NULL) || !EVP_PKEY_set1_RSA(pk, rsa)) goto done;
    RAND_bytes((uint8_t *)&serial, sizeof serial);
    X509_set_version(x, 2);
    ASN1_INTEGER_set_uint64(X509_get_serialNumber(x), serial >> 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -86400);
    X509_gmtime_adj(X509_getm_notAfter(x), 3650L * 86400);
    X509_NAME *name = X509_get_subject_name(x);
    if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8, cn, (int)cnn, -1, 0) ||
        !X509_set_issuer_name(x, name) || !X509_set_pubkey(x, pk) || !X509_sign(x, pk, EVP_sha256())) goto done;
    if (!PEM_write_bio_X509(cb, x) || !PEM_write_bio_PrivateKey(kb, pk, NULL, NULL, 0, NULL, NULL)) goto done;
    int64_t a = bio_take(cb, cert, certn), b = bio_take(kb, key, keyn);
    if (a < 0 || b < 0) goto done;
    *cert_len = (uint64_t)a;
    *key_len = (uint64_t)b;
    rc = 0;
done:
    BIO_free(cb);
    BIO_free(kb);
    X509_free(x);
    EVP_PKEY_free(pk);
    BN_free(e);
    RSA_free(rsa);
    return rc;
}

void rt_random(uint8_t *p, size_t n) { RAND_bytes(p, n); }
