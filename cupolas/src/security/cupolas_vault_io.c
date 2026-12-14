// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_vault_io.c
 * @brief Export domain: encrypted vault export (AES-256-CBC container format;
 *        import 已按功能域拆到 cupolas_vault_import.c).
 */

#include "airy_memory.h"
#include "cupolas_vault_internal.h"

int cupolas_vault_export(cupolas_vault_t *vault, const char *export_path, const char *password,
                         const char *agent_id)
{
    if (!vault || !export_path || !password) {
        return AIRY_ERR_UNKNOWN;
    }

    if (vault->is_locked) {
        return cupolas_ERR_INVALID_PARAM;
    }

#define VAULT_FWRITE(ptr, sz, cnt, fp)           \
    do {                                         \
        if (fwrite(ptr, sz, cnt, fp) != (cnt)) { \
            goto export_fail;                    \
        }                                        \
    } while (0)

#ifdef CUPOLAS_USE_OPENSSL
    FILE *f = fopen(export_path, "wb");
    if (!f) {
        return cupolas_ERR_NULL_POINTER;
    }

    uint8_t file_salt[SALT_SIZE] = {0};
    if (RAND_bytes(file_salt, SALT_SIZE) != 1) {
        fclose(f);
        return cupolas_ERR_OUT_OF_MEMORY;
    }

    uint8_t derived_key_iv[AES_KEY_SIZE + AES_IV_SIZE] = {0};

    if (PKCS5_PBKDF2_HMAC(password, strlen(password), file_salt, SALT_SIZE, 100000, EVP_sha256(),
                          AES_KEY_SIZE + AES_IV_SIZE, derived_key_iv) != 1) {
        fclose(f);
        remove(export_path);
        return cupolas_ERR_BUFFER_TOO_SMALL;
    }

    uint8_t *derived_key = derived_key_iv;
    uint8_t *derived_iv = derived_key_iv + AES_KEY_SIZE;

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) {
        fclose(f);
        remove(export_path);
        return cupolas_ERR_NOT_FOUND;
    }

    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_cbc(), NULL, derived_key, derived_iv) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        fclose(f);
        remove(export_path);
        return cupolas_ERR_ALREADY_EXISTS;
    }

    uint32_t magic = VAULT_MAGIC;
    uint32_t version = VAULT_VERSION;
    VAULT_FWRITE(&magic, sizeof(magic), 1, f);
    VAULT_FWRITE(&version, sizeof(version), 1, f);
    VAULT_FWRITE(file_salt, SALT_SIZE, 1, f);

    time_t now = time(NULL);
    VAULT_FWRITE(&now, sizeof(time_t), 1, f);

    if (agent_id) {
        size_t agent_len = strlen(agent_id);
        VAULT_FWRITE(&agent_len, sizeof(size_t), 1, f);
        VAULT_FWRITE(agent_id, 1, agent_len, f);
    } else {
        size_t zero = 0;
        VAULT_FWRITE(&zero, sizeof(size_t), 1, f);
    }

    uint32_t cred_count = (uint32_t)vault->entry_count;
    VAULT_FWRITE(&cred_count, sizeof(uint32_t), 1, f);

    for (size_t i = 0; i < vault->entry_count; i++) {
        credential_entry_t *entry = &vault->entries[i];

        size_t id_len = strlen(entry->cred_id);
        VAULT_FWRITE(&id_len, sizeof(size_t), 1, f);
        VAULT_FWRITE(entry->cred_id, 1, id_len, f);

        VAULT_FWRITE(&entry->type, sizeof(cupolas_vault_cred_type_t), 1, f);
        VAULT_FWRITE(&entry->encrypted_len, sizeof(size_t), 1, f);

        int out_len = 0;
        int final_len = 0;
        uint8_t *encrypted_buf = (uint8_t *)AIRY_MALLOC(entry->encrypted_len + AES_BLOCK_SIZE);
        if (!encrypted_buf || EVP_EncryptUpdate(ctx, encrypted_buf, &out_len, entry->encrypted_data,
                                                entry->encrypted_len) != 1) {
            AIRY_FREE(encrypted_buf);
            EVP_CIPHER_CTX_free(ctx);
            fclose(f);
            remove(export_path);
            return cupolas_ERR_TIMEOUT;
        }

        if (EVP_EncryptFinal_ex(ctx, encrypted_buf + out_len, &final_len) != 1) {
            AIRY_FREE(encrypted_buf);
            EVP_CIPHER_CTX_free(ctx);
            fclose(f);
            remove(export_path);
            return cupolas_ERR_NOT_SUPPORTED;
        }

        size_t total_encrypted = out_len + final_len;
        VAULT_FWRITE(&total_encrypted, sizeof(size_t), 1, f);
        VAULT_FWRITE(encrypted_buf, 1, total_encrypted, f);
        AIRY_FREE(encrypted_buf);

        VAULT_FWRITE(entry->iv, AES_IV_SIZE, 1, f);
        VAULT_FWRITE(entry->salt, SALT_SIZE, 1, f);

        VAULT_FWRITE(&entry->acl.count, sizeof(size_t), 1, f);
        for (size_t k = 0; k < entry->acl.count; k++) {
            size_t agent_id_len =
                entry->acl.entries[k].agent_id ? strlen(entry->acl.entries[k].agent_id) : 0;
            VAULT_FWRITE(&agent_id_len, sizeof(size_t), 1, f);
            if (agent_id_len > 0) {
                VAULT_FWRITE(entry->acl.entries[k].agent_id, 1, agent_id_len, f);
            }
            VAULT_FWRITE(&entry->acl.entries[k].operations, sizeof(uint32_t), 1, f);
            VAULT_FWRITE(&entry->acl.entries[k].expires_at, sizeof(uint64_t), 1, f);
            VAULT_FWRITE(&entry->acl.entries[k].access_count, sizeof(uint32_t), 1, f);
            VAULT_FWRITE(&entry->acl.entries[k].max_access_count, sizeof(uint32_t), 1, f);
        }

        {
            const char *meta_fields[] = {entry->metadata.cred_id, entry->metadata.description,
                                         entry->metadata.service, entry->metadata.account};
            for (int m = 0; m < 4; m++) {
                size_t field_len = meta_fields[m] ? strlen(meta_fields[m]) : 0;
                VAULT_FWRITE(&field_len, sizeof(size_t), 1, f);
                if (field_len > 0) {
                    VAULT_FWRITE(meta_fields[m], 1, field_len, f);
                }
            }
            VAULT_FWRITE(&entry->metadata.type, sizeof(cupolas_vault_cred_type_t), 1, f);
            VAULT_FWRITE(&entry->metadata.created_at, sizeof(uint64_t), 1, f);
            VAULT_FWRITE(&entry->metadata.updated_at, sizeof(uint64_t), 1, f);
            VAULT_FWRITE(&entry->metadata.expires_at, sizeof(uint64_t), 1, f);
            VAULT_FWRITE(&entry->metadata.is_accessible, sizeof(bool), 1, f);
        }
    }

    EVP_CIPHER_CTX_free(ctx);
    fclose(f);

    if (vault->config.enable_audit) {
        AIRY_LOG_INFO("[VAULT] Export completed: %zu credentials to %s", vault->entry_count,
                 export_path);
    }

    return 0;

export_fail:
    EVP_CIPHER_CTX_free(ctx);
    fclose(f);
    remove(export_path);
    return cupolas_ERR_UNKNOWN;

#else
    (void)agent_id;
    return cupolas_VAULT_ERR_CRYPTO_UNAVAILABLE;
#endif
}
