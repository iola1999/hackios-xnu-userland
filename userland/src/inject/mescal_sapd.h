/*
 * mescal_sapd.h: minimal loopback client for the local sapd signing service.
 *
 * Forwards request bytes to sapd's POST /sign on 127.0.0.1 and returns the raw
 * signature. Pure POSIX sockets, no Objective-C, so the signing-forward logic
 * can be unit-tested on the host against a stand-in server (see
 * tools/tests/test-mescal-sapd.py). The injection library and the test share
 * this one implementation.
 */
#ifndef ANNIBALE_MESCAL_SAPD_H
#define ANNIBALE_MESCAL_SAPD_H

#include <stddef.h>
#include <stdint.h>

/*
 * Sign in_len bytes at in by POSTing them to 127.0.0.1:port /sign.
 *
 * On success returns 0, stores a malloc'd copy of the signature in *out and its
 * length in *out_len; the caller owns *out and must free() it. A 200 response
 * with an empty body is treated as failure, matching the fall-back-to-original
 * contract (an empty signature is never valid).
 *
 * Returns a negative value on every failure: connect refused or timed out, send
 * or receive error or timeout, malformed response, any status other than 200,
 * or an empty body. *out and *out_len are left untouched on failure. The caller
 * falls back to the original signer on any negative return; this function never
 * aborts and performs no logging.
 *
 * timeout_ms bounds each of the connect, send and receive phases separately
 * (<= 0 selects a built-in default). The call opens a fresh socket and holds no
 * shared state, so concurrent calls from multiple threads are safe.
 */
int mescal_sapd_sign(uint16_t port, const void *in, size_t in_len,
                     void **out, size_t *out_len, int timeout_ms);

#endif /* ANNIBALE_MESCAL_SAPD_H */
