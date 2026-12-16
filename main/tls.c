#include "tls.h"
#include "clock.h"
#include "net.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "nvs.h"

static const char *TAG = "tls";

#define VALID_DAYS 800                   // Apple devices refuse certificates valid for more than 825 days
#define PEM_MAX    1600

static char s_cert[PEM_MAX], s_key[PEM_MAX];

static void stamp(time_t t, char *out, size_t len)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, len, "%Y%m%d%H%M%S", &tm);
}

// When the firmware was built: the earliest the clock can honestly be, used if the time is not known yet.
static time_t build_time(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = "";
    struct tm tm = { 0 };
    sscanf(__DATE__, "%3s %d %d", mon, &tm.tm_mday, &tm.tm_year);
    const char *at = strstr(months, mon);
    tm.tm_mon = at ? (at - months) / 3 : 0;
    tm.tm_year -= 1900;
    return mktime(&tm) - 86400;          // a day early, to be safe across time zones
}

static esp_err_t generate(void)
{
    int64_t t0 = esp_timer_get_time();
    mbedtls_pk_context key;
    mbedtls_x509write_cert crt;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context rng;
    mbedtls_pk_init(&key);
    mbedtls_x509write_crt_init(&crt);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&rng);

    // Extra seed material on top of the chip's random number generator.
    uint8_t extra[40];
    esp_fill_random(extra, 32);
    memcpy(extra + 32, &t0, 8);

    static const uint8_t hotspot_ip[4] = { 192, 168, 4, 1 };
    mbedtls_x509_san_list san_ip = { .node = { .type = MBEDTLS_X509_SAN_IP_ADDRESS,
        .san.unstructured_name = { .p = (unsigned char *)hotspot_ip, .len = 4 } } };
    mbedtls_x509_san_list san_short = { .node = { .type = MBEDTLS_X509_SAN_DNS_NAME,
        .san.unstructured_name = { .p = (unsigned char *)NET_HOSTNAME, .len = strlen(NET_HOSTNAME) } }, .next = &san_ip };
    mbedtls_x509_san_list san_local = { .node = { .type = MBEDTLS_X509_SAN_DNS_NAME,
        .san.unstructured_name = { .p = (unsigned char *)NET_HOSTNAME ".local", .len = strlen(NET_HOSTNAME ".local") } },
        .next = &san_short };
    mbedtls_asn1_sequence server_auth = { .buf = { .tag = MBEDTLS_ASN1_OID, .p = (unsigned char *)MBEDTLS_OID_SERVER_AUTH,
        .len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH) } };

    time_t from = clock_is_synced() ? time(NULL) - 86400 : build_time();
    char not_before[16], not_after[16];
    uint8_t serial[8];
    stamp(from, not_before, sizeof(not_before));
    stamp(from + (time_t)VALID_DAYS * 86400, not_after, sizeof(not_after));
    esp_fill_random(serial, sizeof(serial));
    serial[0] = (serial[0] & 0x7f) | 0x01;                     // positive and non-zero

    const char *name = "CN=" NET_HOSTNAME ".local,O=Shed sound recorder";
    int err = mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &entropy, extra, sizeof(extra));
    err = err ? err : mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    err = err ? err : mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), mbedtls_ctr_drbg_random, &rng);
    mbedtls_x509write_crt_set_subject_key(&crt, &key);
    mbedtls_x509write_crt_set_issuer_key(&crt, &key);           // self-signed
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    err = err ? err : mbedtls_x509write_crt_set_subject_name(&crt, name);
    err = err ? err : mbedtls_x509write_crt_set_issuer_name(&crt, name);
    err = err ? err : mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial));
    err = err ? err : mbedtls_x509write_crt_set_validity(&crt, not_before, not_after);
    // Marked as its own authority so a phone can be told to trust this one certificate.
    err = err ? err : mbedtls_x509write_crt_set_basic_constraints(&crt, 1, 0);
    err = err ? err : mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_KEY_CERT_SIGN);
    err = err ? err : mbedtls_x509write_crt_set_ext_key_usage(&crt, &server_auth);
    err = err ? err : mbedtls_x509write_crt_set_subject_alternative_name(&crt, &san_local);
    err = err ? err : mbedtls_x509write_crt_set_subject_key_identifier(&crt);
    err = err ? err : mbedtls_x509write_crt_pem(&crt, (unsigned char *)s_cert, sizeof(s_cert), mbedtls_ctr_drbg_random, &rng);
    err = err ? err : mbedtls_pk_write_key_pem(&key, (unsigned char *)s_key, sizeof(s_key));

    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&key);
    mbedtls_ctr_drbg_free(&rng);
    mbedtls_entropy_free(&entropy);
    if (err) {
        ESP_LOGE(TAG, "could not make a certificate: -0x%04x", -err);
        return ESP_FAIL;
    }
    nvs_handle_t nvs;
    if (nvs_open("tls", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "cert", s_cert);
        nvs_set_str(nvs, "key", s_key);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGW(TAG, "RESULT made a new HTTPS certificate in %lld ms, valid %s to %s", (esp_timer_get_time() - t0) / 1000,
             not_before, not_after);
    return ESP_OK;
}

// True if the stored certificate is still usable.
static bool stored_ok(void)
{
    nvs_handle_t nvs;
    size_t cert_len = sizeof(s_cert), key_len = sizeof(s_key);
    if (nvs_open("tls", NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    bool ok = nvs_get_str(nvs, "cert", s_cert, &cert_len) == ESP_OK && nvs_get_str(nvs, "key", s_key, &key_len) == ESP_OK;
    nvs_close(nvs);
    if (!ok) {
        return false;
    }
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    ok = mbedtls_x509_crt_parse(&crt, (const unsigned char *)s_cert, strlen(s_cert) + 1) == 0;
    if (ok && clock_is_synced()) {
        // Renew once expired. Phones will need to be told to trust the new one.
        struct tm tm = { .tm_year = crt.valid_to.year - 1900, .tm_mon = crt.valid_to.mon - 1, .tm_mday = crt.valid_to.day };
        ok = time(NULL) < mktime(&tm);
    }
    mbedtls_x509_crt_free(&crt);
    return ok;
}

esp_err_t tls_identity(const char **cert_pem, size_t *cert_len, const char **key_pem, size_t *key_len)
{
    if (!stored_ok() && generate() != ESP_OK) {
        return ESP_FAIL;
    }
    *cert_pem = s_cert;
    *cert_len = strlen(s_cert) + 1;
    *key_pem = s_key;
    *key_len = strlen(s_key) + 1;
    return ESP_OK;
}
