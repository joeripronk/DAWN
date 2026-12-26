// based on:
// https://github.com/vedantk/gcrypt-example/blob/master/gcry.cc

#include <gcrypt.h>
#include <string.h>

#include "utils.h"
#include "memory_utils.h"
#include "crypto.h"

#define GCRY_CIPHER GCRY_CIPHER_AES128   // Pick the cipher here
#define GCRY_C_MODE GCRY_CIPHER_MODE_ECB // Pick the cipher mode here

gcry_cipher_hd_t gcry_cipher_hd;

// The handle is used from the uloop thread (send) and the UDP receive thread (receive)
static pthread_mutex_t gcry_mutex = PTHREAD_MUTEX_INITIALIZER;

void gcrypt_init() {
    if (!gcry_check_version(GCRYPT_VERSION)) {
        dawnlog_error("gcrypt: library version mismatch");
    }
    gcry_error_t err = 0;
    err = gcry_control(GCRYCTL_SUSPEND_SECMEM_WARN);
    err |= gcry_control(GCRYCTL_INIT_SECMEM, 16384, 0);
    err |= gcry_control(GCRYCTL_RESUME_SECMEM_WARN);
    err |= gcry_control(GCRYCTL_INITIALIZATION_FINISHED, 0);

    if (err) {
        dawnlog_error("gcrypt: failed initialization");
    }
}

int gcrypt_set_key_and_iv(const char *key, const char *iv) {
    size_t keylen = gcry_cipher_get_algo_keylen(GCRY_CIPHER);
    size_t blklen = gcry_cipher_get_algo_blklen(GCRY_CIPHER);
    gcry_error_t err;

    err = gcry_cipher_open(
            &gcry_cipher_hd, // gcry_cipher_hd_t *
            GCRY_CIPHER,   // int
            GCRY_C_MODE,   // int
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

    err = gcry_cipher_setiv(gcry_cipher_hd, iv, blklen);
    if (err) {
        dawnlog_error("gcry_cipher_setiv failed:  %s/%s\n",
                gcry_strsource(err),
                gcry_strerror(err));
        gcry_cipher_close(gcry_cipher_hd);
        gcry_cipher_hd = NULL;
        return -1;
    }

    return 0;
}

// free out buffer after using!
char *gcrypt_encrypt_msg(char *msg, size_t msg_length, int *out_length) {
    // AES needs whole blocks.  The input is padded in a copy, so that the
    // caller's buffer is never read past its length.
    size_t padded_length = msg_length;
    if (0U != (padded_length & 0xfU))
        padded_length += 0x10U - (padded_length & 0xfU);

    char *padded = dawn_calloc(1, padded_length);
    if (!padded) {
        dawnlog_error("gcry_cipher_encrypt error: not enough memory\n");
        return NULL;
    }
    memcpy(padded, msg, msg_length);

    char *out = dawn_malloc(padded_length);
    if (!out) {
        dawn_free(padded);
        dawnlog_error("gcry_cipher_encrypt error: not enough memory\n");
        return NULL;
    }

    gcry_error_t err;
    pthread_mutex_lock(&gcry_mutex);
    if (gcry_cipher_hd)
        err = gcry_cipher_encrypt(gcry_cipher_hd, out, padded_length, padded, padded_length);
    else
        err = GPG_ERR_NO_CIPHER;
    pthread_mutex_unlock(&gcry_mutex);

    dawn_free(padded);

    if (err) {
        dawnlog_error("gcry_cipher_encrypt failed:  %s/%s\n",
                gcry_strsource(err),
                gcry_strerror(err));
        dawn_free(out);
        return NULL;
    }
    *out_length = padded_length;
    return out;
}

// free out buffer after using!
char *gcrypt_decrypt_msg(char *msg, size_t msg_length) {
    // Only whole blocks can be decrypted
    if (msg_length == 0 || (msg_length & 0xfU)) {
        dawnlog_error("gcry_cipher_decrypt error: invalid length %zu\n", msg_length);
        return NULL;
    }

    // One extra byte so that the plaintext can always be terminated
    char *out_buffer = dawn_malloc(msg_length + 1);
    if (!out_buffer) {
        dawnlog_error("gcry_cipher_decrypt error: not enough memory\n");
        return NULL;
    }

    gcry_error_t err;
    pthread_mutex_lock(&gcry_mutex);
    if (gcry_cipher_hd)
        err = gcry_cipher_decrypt(gcry_cipher_hd, out_buffer, msg_length, msg, msg_length);
    else
        err = GPG_ERR_NO_CIPHER;
    pthread_mutex_unlock(&gcry_mutex);

    if (err) {
        dawnlog_error("gcry_cipher_decrypt failed:  %s/%s\n",
                gcry_strsource(err),
                gcry_strerror(err));
        dawn_free(out_buffer);
        return NULL;
    }

    out_buffer[msg_length] = '\0';
    size_t str_length = strnlen(out_buffer, msg_length);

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

