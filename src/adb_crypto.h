/* adb_crypto.h —— ADB 主机认证的最小密码学工具 */
#ifndef ADB_CRYPTO_H
#define ADB_CRYPTO_H

#include "adb_key.h"

void adb_sha1(const void *data, unsigned int len, unsigned char out[20]);
int  adb_rsa_sign_sha1(const unsigned char *msg, int msg_len, unsigned char out[256]);
void adb_pubkey(unsigned char out[524]);

#endif
