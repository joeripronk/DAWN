#ifndef DAWN_CRYPTO_H
#define DAWN_CRYPTO_H

#include <stddef.h>

// Encryption schemes selected by the network config option enc_mode. Both
// peers must use the same one; the wire format differs between them.
#define DAWN_ENC_MODE_ECB 0  // legacy AES-128-ECB, no integrity
#define DAWN_ENC_MODE_GCM 1  // AES-128-GCM, per-message nonce + tag (default)

/**
 * Select the encryption scheme. Call before gcrypt_set_key_and_iv().
 * @param mode DAWN_ENC_MODE_ECB or DAWN_ENC_MODE_GCM
 */
void gcrypt_set_enc_mode(int mode);

/**
 * Initialize gcrypt.
 * Has to be called before using the other functions!
 * @return 0 on success, -1 on failure
 */
int gcrypt_init();

/**
 * Release the cipher handle opened by gcrypt_set_key_and_iv().
 */
void gcrypt_done();

/**
 * Set the Key and the iv.
 * @param key
 * @param iv
 * @return 0 on success, -1 on failure
 */
int gcrypt_set_key_and_iv(const char *key, const char *iv);

/**
 * Function that encrypts the message.
 * Free the string after using it!
 * @param msg
 * @param msg_length
 * @param out_length
 * @return the encrypted string.
 */
char *gcrypt_encrypt_msg(char *msg, size_t msg_length, int *out_length);

/**
 * FUnction that decrypts a message.
 * Free the string after using it!
 * @param msg
 * @param msg_length
 * @return the decrypted string.
 */
char *gcrypt_decrypt_msg(char *msg, size_t msg_length);

#endif //DAWN_CRYPTO_H
