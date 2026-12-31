// based on:
// https://github.com/vedantk/gcrypt-example/blob/master/gcry.cc

#include <gcrypt.h>
#include <string.h>
#include <stdbool.h>

#include "utils.h"
#include "memory_utils.h"
#include "crypto.h"

#define GCRY_CIPHER GCRY_CIPHER_AES128   // Pick the cipher here

// Encryption schemes. The mode is fixed at startup from the network config
// (enc_mode); both peers must use the same one for the wire format to match.
#define DAWN_ENC_MODE_ECB 0  // legacy: AES-128-ECB, no integrity, fixed IV (dead)
#define DAWN_ENC_MODE_GCM 1  // authenticated: AES-128-GCM, per-message nonce + tag

#define GCM_NONCE_LEN 12
#define GCM_TAG_LEN   16

gcry_cipher_hd_t gcry_cipher_hd;

// The handle is used from the uloop thread (send) and the UDP receive thread (receive)
static pthread_mutex_t gcry_mutex = PTHREAD_MUTEX_INITIALIZER;

static int enc_mode = DAWN_ENC_MODE_GCM;

void gcrypt_set_enc_mode(int mode) {
    enc_mode = (mode == DAWN_ENC_MODE_ECB) ? DAWN_ENC_MODE_ECB : DAWN_ENC_MODE_GCM;
}

int gcrypt_init() {
    if (!gcry_check_version(GCRYPT_VERSION)) {
        dawnlog_error("gcrypt: library version mismatch");
        return -1;
    }
    gcry_error_t err = 0;
    err = gcry_control(GCRYCTL_SUSPEND_SECMEM_WARN);
    err |= gcry_control(GCRYCTL_INIT_SECMEM, 16384, 0);
    err |= gcry_control(GCRYCTL_RESUME_SECMEM_WARN);
    err |= gcry_control(GCRYCTL_INITIALIZATION_FINISHED, 0);

    if (err) {
        dawnlog_error("gcrypt: failed initialization");
        return -1;
    }

    return 0;
}

// Release the cipher handle. Safe to call when none was opened.
void gcrypt_done() {
    if (gcry_cipher_hd) {
        gcry_cipher_close(gcry_cipher_hd);
        gcry_cipher_hd = NULL;
    }
}

int gcrypt_set_key_and_iv(const char *key, const char *iv) {
    size_t keylen = gcry_cipher_get_algo_keylen(GCRY_CIPHER);
    size_t blklen = gcry_cipher_get_algo_blklen(GCRY_CIPHER);
    gcry_error_t err;

    // The key is used verbatim, so a configured key of the wrong length would
    // be silently zero-padded or truncated. Reject it instead.
    if (strlen(key) != keylen) {
        dawnlog_error("gcrypt: shared_key must be exactly %zu characters, got %zu\n",
                keylen, strlen(key));
        return -1;
    }

    int mode = (enc_mode == DAWN_ENC_MODE_ECB) ? GCRY_CIPHER_MODE_ECB : GCRY_CIPHER_MODE_GCM;

    err = gcry_cipher_open(
            &gcry_cipher_hd, // gcry_cipher_hd_t *
            GCRY_CIPHER,   // int
            mode,          // int
            0);
    if (err) {
        dawnlog_error("gcry_cipher_open failed:  %s/%s\n",
                gcry_strsource(err),
                gcry_strerror(err));
        return -1;
    }

    err = gcry_cipher_setkey(gcry_cipher_hd, key, keylen);
    if (err) {
        dawnlog_error("gcry_cipher_setkey failed:  %s/%s\n",
                gcry_strsource(err),
                gcry_strerror(err));
        gcry_cipher_close(gcry_cipher_hd);
        gcry_cipher_hd = NULL;
        return -1;
    }

    // The configured iv is only meaningful for the legacy ECB mode, and even
    // there gcrypt ignores it; GCM uses a per-message nonce instead.
    if (mode == GCRY_CIPHER_MODE_ECB) {
        err = gcry_cipher_setiv(gcry_cipher_hd, iv, blklen);
        if (err) {
            dawnlog_error("gcry_cipher_setiv failed:  %s/%s\n",
                    gcry_strsource(err),
                    gcry_strerror(err));
            gcry_cipher_close(gcry_cipher_hd);
            gcry_cipher_hd = NULL;
            return -1;
        }
    }

    return 0;
}

// free out buffer after using!
char *gcrypt_encrypt_msg(char *msg, size_t msg_length, int *out_length) {
    gcry_error_t err;
    char *out;
    size_t out_len;
    unsigned char nonce[GCM_NONCE_LEN];
    bool is_gcm = (enc_mode == DAWN_ENC_MODE_GCM);

    if (is_gcm) {
        void *rnd = gcry_random_bytes(GCM_NONCE_LEN, GCRY_STRONG_RANDOM);
        if (!rnd) {
            dawnlog_error("gcry_cipher_encrypt error: no random\n");
            return NULL;
        }
        memcpy(nonce, rnd, GCM_NONCE_LEN);
        gcry_free(rnd);
        // nonce || ciphertext || tag
        out_len = GCM_NONCE_LEN + msg_length + GCM_TAG_LEN;
    } else {
        // AES needs whole blocks.  The input is padded in a copy, so that the
        // caller's buffer is never read past its length.
        out_len = msg_length;
        if (0U != (out_len & 0xfU))
            out_len += 0x10U - (out_len & 0xfU);
    }

    out = dawn_malloc(out_len);
    if (!out) {
        dawnlog_error("gcry_cipher_encrypt error: not enough memory\n");
        return NULL;
    }

    pthread_mutex_lock(&gcry_mutex);
    if (!gcry_cipher_hd) {
        err = GPG_ERR_NO_CIPHER;
    } else if (is_gcm) {
        memcpy(out, nonce, GCM_NONCE_LEN);
        err = gcry_cipher_setiv(gcry_cipher_hd, nonce, GCM_NONCE_LEN);
        if (!err)
            err = gcry_cipher_encrypt(gcry_cipher_hd, out + GCM_NONCE_LEN,
                    msg_length + GCM_TAG_LEN, msg, msg_length);
    } else {
        char *padded = dawn_calloc(1, out_len);
        if (!padded) {
            err = GPG_ERR_ENOMEM;
        } else {
            memcpy(padded, msg, msg_length);
            err = gcry_cipher_encrypt(gcry_cipher_hd, out, out_len, padded, out_len);
            dawn_free(padded);
        }
    }
    pthread_mutex_unlock(&gcry_mutex);

    if (err) {
        dawnlog_error("gcry_cipher_encrypt failed:  %s/%s\n",
                gcry_strsource(err),
                gcry_strerror(err));
        dawn_free(out);
        return NULL;
    }
    *out_length = (int)out_len;
    return out;
}

// free out buffer after using!
char *gcrypt_decrypt_msg(char *msg, size_t msg_length) {
    gcry_error_t err;
    bool is_gcm = (enc_mode == DAWN_ENC_MODE_GCM);
    size_t pt_len;
    size_t in_len;   // bytes fed to gcry_cipher_decrypt
    size_t buf_len;  // bytes to allocate for the output buffer

    if (is_gcm) {
        if (msg_length < GCM_NONCE_LEN + GCM_TAG_LEN) {
            dawnlog_error("gcry_cipher_decrypt error: short GCM message %zu\n", msg_length);
            return NULL;
        }
        pt_len = msg_length - GCM_NONCE_LEN - GCM_TAG_LEN;
        // The input is ciphertext + tag; GCM decrypt needs outsize >= inlen,
        // so the buffer must hold the whole input, not just the plaintext.
        in_len = msg_length - GCM_NONCE_LEN;
        buf_len = in_len + 1;
    } else {
        // Only whole blocks can be decrypted
        if (msg_length == 0 || (msg_length & 0xfU)) {
            dawnlog_error("gcrypt_decrypt_msg error: invalid length %zu\n", msg_length);
            return NULL;
        }
        pt_len = msg_length;
        in_len = pt_len;
        buf_len = pt_len + 1;
    }

    // One extra byte so that the plaintext can always be terminated
    char *out_buffer = dawn_malloc(buf_len);
    if (!out_buffer) {
        dawnlog_error("gcrypt_decrypt_msg error: not enough memory\n");
        return NULL;
    }

    pthread_mutex_lock(&gcry_mutex);
    if (!gcry_cipher_hd) {
        err = GPG_ERR_NO_CIPHER;
    } else if (is_gcm) {
        err = gcry_cipher_setiv(gcry_cipher_hd, msg, GCM_NONCE_LEN);
        if (!err)
            // gcrypt verifies the tag and reports GPG_ERR_CHECKSUM on mismatch
            err = gcry_cipher_decrypt(gcry_cipher_hd, out_buffer, in_len,
                    msg + GCM_NONCE_LEN, in_len);
    } else {
        err = gcry_cipher_decrypt(gcry_cipher_hd, out_buffer, in_len, msg, in_len);
    }
    pthread_mutex_unlock(&gcry_mutex);

    if (err) {
        dawnlog_error("gcry_cipher_decrypt failed:  %s/%s\n",
                gcry_strsource(err),
                gcry_strerror(err));
        dawn_free(out_buffer);
        return NULL;
    }

    out_buffer[pt_len] = '\0';
    size_t str_length = strnlen(out_buffer, pt_len);

    char *out = dawn_malloc(str_length + 1);
    if (!out) {
        dawn_free(out_buffer);
        dawnlog_error("gcry_cipher_decrypt error: not enough memory\n");
        return NULL;
    }
    memcpy(out, out_buffer, str_length + 1);

    dawn_free(out_buffer);
    return out;
}

