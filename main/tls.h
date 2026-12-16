#pragma once
#include <stddef.h>
#include "esp_err.h"

// The recorder's own HTTPS identity: a private key and a self-signed certificate
// for sound.local, made on the board the first time and kept there. The key
// never leaves the board. Lengths include the terminating NUL, as the TLS library wants.
esp_err_t tls_identity(const char **cert_pem, size_t *cert_len, const char **key_pem, size_t *key_len);
