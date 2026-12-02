/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stddef.h>
#include <stdint.h>

void sha256(const void *data, size_t len, uint8_t out[32]);

/* PKCE (RFC 7636): verifier = base64url(32 random bytes), challenge = base64url(SHA-256(verifier)).
   Both outputs are malloc'd. */
void pkce_from_random(const uint8_t rnd[32], char **verifier, char **challenge);
