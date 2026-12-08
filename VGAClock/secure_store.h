// secure_store.h - credential storage for the VGA clock sketches (ESP32 core 2.0.x and ESP32-S3 core 3.x)
//
//  * Admin password: never stored. Only a salted PBKDF2-HMAC-SHA256 hash (16-byte random salt,
//    10000 iterations) is kept, plus the hash ArduinoOTA needs (SHA-256 on core 3.x, MD5 on core 2.x).
//    Login checks recompute the hash; a successful login is cached in RAM so the page stays fast.
//  * Wi-Fi password and WPA2-Enterprise password: these must be recoverable (the Wi-Fi stack needs
//    them in clear text), so they are encrypted with AES-256-GCM. Each record carries its own random
//    nonce, an authentication tag, and is bound to its field name (AAD), so records can't be swapped.
//  * Encryption key:
//      - ESP32-S3 with a provisioned eFuse key: key = HMAC-SHA256(eFuse key, label), computed by the
//        HMAC peripheral. The eFuse key is read-protected; software, a flash dump or a JTAG memory read
//        cannot get it. Copying the flash to another chip gives nothing.
//      - Otherwise (classic ESP32, or S3 not provisioned): key derived from the chip's factory MAC.
//        This binds the data to the chip and keeps passwords out of a plain flash dump / `strings`, but
//        someone with the dump AND this source code can recompute it. Real protection on the classic
//        ESP32 needs flash encryption (ESP-IDF / custom bootloader, not available from Arduino IDE).
//
// Values in RAM are clear text while the clock runs; that is unavoidable for Wi-Fi.
#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include "esp_idf_version.h"
#include "esp_system.h"
#include "esp_mac.h"
#if ESP_IDF_VERSION_MAJOR >= 5
#include "esp_random.h"
#endif
#include "mbedtls/md.h"
#include "mbedtls/gcm.h"
#include "mbedtls/base64.h"
#include "soc/soc_caps.h"

#if SOC_HMAC_SUPPORTED && ESP_IDF_VERSION_MAJOR >= 5
#define SEC_HAS_HW_KEY 1
#include "esp_hmac.h"
#include "esp_efuse.h"
#else
#define SEC_HAS_HW_KEY 0
#endif

namespace sec {

static const char *NS          = "vgasec";            // own NVS namespace for secrets
static const char *KEY_LABEL   = "VGAClock secret store v1";
static const uint32_t PBKDF2_ITER = 10000;

static uint8_t  gKey[32];
static uint8_t  gKeySrc = 0;                          // 0 = chip-bound (MAC), 1 = eFuse HMAC key
static uint8_t  gAdmSalt[16], gAdmHash[32];
static uint32_t gAdmIter = PBKDF2_ITER;
static bool     gAdmValid = false, gAdmDefault = true;
static String   gOtaHash;
static uint8_t  gAuthCache[32];
static bool     gAuthCacheValid = false;
static uint8_t  gFailCount = 0;
static uint32_t gLockUntil = 0;

// ---------------------------------------------------------------- primitives
static bool ctEqual(const uint8_t *a, const uint8_t *b, size_t n) {
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
  return d == 0;
}

static void sha256(const void *in, size_t len, uint8_t out[32]) {
  mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)in, len, out);
}

static String toHex(const uint8_t *b, size_t n) {
  static const char *h = "0123456789abcdef";
  String s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; i++) { s += h[b[i] >> 4]; s += h[b[i] & 15]; }
  return s;
}

// PBKDF2-HMAC-SHA256, one 32-byte output block (portable across mbedTLS 2.x / 3.x)
static void pbkdf2(const String &pw, const uint8_t *salt, size_t saltLen, uint32_t iter, uint8_t out[32]) {
  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
  mbedtls_md_hmac_starts(&ctx, (const unsigned char *)pw.c_str(), pw.length());
  uint8_t u[32], blk[4] = { 0, 0, 0, 1 };
  mbedtls_md_hmac_update(&ctx, salt, saltLen);
  mbedtls_md_hmac_update(&ctx, blk, 4);
  mbedtls_md_hmac_finish(&ctx, u);
  memcpy(out, u, 32);
  for (uint32_t i = 1; i < iter; i++) {
    mbedtls_md_hmac_reset(&ctx);
    mbedtls_md_hmac_update(&ctx, u, 32);
    mbedtls_md_hmac_finish(&ctx, u);
    for (int k = 0; k < 32; k++) out[k] ^= u[k];
    if ((i & 1023) == 0) yield();
  }
  mbedtls_md_free(&ctx);
  memset(u, 0, sizeof(u));
}

// ---------------------------------------------------------------- key management
#if SEC_HAS_HW_KEY
static bool hwKeyBlock(esp_efuse_block_t &blk) { return esp_efuse_find_purpose(ESP_EFUSE_KEY_PURPOSE_HMAC_UP, &blk); }
#endif

static bool hwKeyAvailable() {
#if SEC_HAS_HW_KEY
  esp_efuse_block_t b;
  return hwKeyBlock(b);
#else
  return false;
#endif
}

static bool hwKeySupported() { return SEC_HAS_HW_KEY; }

// fills k for the given key source; false if that source isn't available on this chip
static bool deriveKeyFor(uint8_t src, uint8_t k[32]) {
  if (src == 1) {
#if SEC_HAS_HW_KEY
    esp_efuse_block_t b;
    if (!hwKeyBlock(b)) return false;
    hmac_key_id_t id = (hmac_key_id_t)((int)b - (int)EFUSE_BLK_KEY0);
    return esp_hmac_calculate(id, KEY_LABEL, strlen(KEY_LABEL), k) == ESP_OK;
#else
    return false;
#endif
  }
  uint8_t buf[64], mac[6];
  esp_efuse_mac_get_default(mac);
  size_t n = strlen(KEY_LABEL);
  memcpy(buf, KEY_LABEL, n);
  memcpy(buf + n, mac, 6);
  sha256(buf, n + 6, k);
  memset(buf, 0, sizeof(buf));
  return true;
}

static void initKey() {
  gKeySrc = (hwKeyAvailable() && deriveKeyFor(1, gKey)) ? 1 : 0;
  if (!gKeySrc) deriveKeyFor(0, gKey);
}

static const char *keySourceName() {
  if (gKeySrc == 1) return "eFuse HMAC key (hardware)";
  return hwKeySupported() ? "chip-bound key (eFuse key not provisioned)" : "chip-bound key (no hardware key on this chip)";
}

// Burns a random 256-bit key into a free eFuse key block (purpose HMAC_UP, read-protected).
// IRREVERSIBLE. Caller must re-save the secrets afterwards (they are re-encrypted with the new key).
static bool provisionHwKey(String &err) {
#if SEC_HAS_HW_KEY
  if (hwKeyAvailable()) { err = "a hardware key is already provisioned"; return false; }
  esp_efuse_block_t blk = esp_efuse_find_unused_key_block();
  if (blk == EFUSE_BLK_KEY_MAX) { err = "no free eFuse key block"; return false; }
  uint8_t k[32];
  esp_fill_random(k, sizeof(k));            // hardware RNG; Wi-Fi is running, so it is a true RNG
  esp_err_t e = esp_efuse_write_key(blk, ESP_EFUSE_KEY_PURPOSE_HMAC_UP, k, sizeof(k));
  memset(k, 0, sizeof(k));
  if (e != ESP_OK) { err = String("eFuse write failed: ") + esp_err_to_name(e); return false; }
  initKey();
  if (gKeySrc != 1) { err = "key burned but HMAC peripheral not usable"; return false; }
  return true;
#else
  err = "this chip has no HMAC peripheral";
  return false;
#endif
}

// ---------------------------------------------------------------- encrypted values
// record: [0]=version 1 [1]=key source [2..13]=nonce [14..29]=GCM tag [30..]=ciphertext
static bool putSecret(Preferences &p, const char *name, const String &val) {
  if (!val.length()) { p.remove(name); return true; }
  size_t n = val.length();
  uint8_t *rec = (uint8_t *)malloc(30 + n);
  if (!rec) return false;
  rec[0] = 1;
  rec[1] = gKeySrc;
  esp_fill_random(rec + 2, 12);
  mbedtls_gcm_context g;
  mbedtls_gcm_init(&g);
  bool ok = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, gKey, 256) == 0 &&
            mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, n, rec + 2, 12,
                                      (const unsigned char *)name, strlen(name),
                                      (const unsigned char *)val.c_str(), rec + 30, 16, rec + 14) == 0;
  mbedtls_gcm_free(&g);
  if (ok) ok = p.putBytes(name, rec, 30 + n) == 30 + n;
  free(rec);
  return ok;
}

static String getSecret(Preferences &p, const char *name, bool *ok = nullptr) {
  if (ok) *ok = true;
  size_t len = p.getBytesLength(name);
  if (len == 0) return String();
  if (len < 31 || len > 4096) { if (ok) *ok = false; return String(); }
  uint8_t *rec = (uint8_t *)malloc(len);
  char *pt = (char *)malloc(len - 30 + 1);
  String out;
  bool good = false;
  if (rec && pt && p.getBytes(name, rec, len) == len && rec[0] == 1) {
    uint8_t k[32];
    if (deriveKeyFor(rec[1], k)) {
      mbedtls_gcm_context g;
      mbedtls_gcm_init(&g);
      good = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, k, 256) == 0 &&
             mbedtls_gcm_auth_decrypt(&g, len - 30, rec + 2, 12, (const unsigned char *)name, strlen(name),
                                      rec + 14, 16, rec + 30, (unsigned char *)pt) == 0;
      mbedtls_gcm_free(&g);
      memset(k, 0, sizeof(k));
    }
    if (good) { pt[len - 30] = 0; out = pt; }
    memset(pt, 0, len - 30 + 1);
  }
  free(rec);
  free(pt);
  if (ok) *ok = good;
  return out;
}

// ---------------------------------------------------------------- admin password
static String otaHashOf(const String &pw) {
  uint8_t h[32];
#if ESP_IDF_VERSION_MAJOR >= 5
  sha256(pw.c_str(), pw.length(), h);                   // ArduinoOTA on core 3.x: SHA-256
  return toHex(h, 32);
#else
  mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_MD5), (const unsigned char *)pw.c_str(), pw.length(), h);
  return toHex(h, 16);                                  // ArduinoOTA on core 2.x: MD5
#endif
}

static void setAdminPassword(Preferences &p, const String &pw, bool isDefault) {
  esp_fill_random(gAdmSalt, sizeof(gAdmSalt));
  gAdmIter = PBKDF2_ITER;
  pbkdf2(pw, gAdmSalt, sizeof(gAdmSalt), gAdmIter, gAdmHash);
  gOtaHash = otaHashOf(pw);
  gAdmValid = true;
  gAdmDefault = isDefault;
  gAuthCacheValid = false;
  p.putBytes("adm_salt", gAdmSalt, sizeof(gAdmSalt));
  p.putBytes("adm_hash", gAdmHash, sizeof(gAdmHash));
  p.putUInt("adm_iter", gAdmIter);
  p.putString("ota_hash", gOtaHash);
  p.putBool("adm_def", isDefault);
}

static void loadAdmin(Preferences &p) {
  gAdmValid = p.getBytes("adm_salt", gAdmSalt, sizeof(gAdmSalt)) == sizeof(gAdmSalt) &&
              p.getBytes("adm_hash", gAdmHash, sizeof(gAdmHash)) == sizeof(gAdmHash);
  gAdmIter = p.getUInt("adm_iter", PBKDF2_ITER);
  gOtaHash = p.getString("ota_hash", "");
  gAdmDefault = p.getBool("adm_def", true);
}

static const String &otaPasswordHash() { return gOtaHash; }
static bool adminIsDefault() { return gAdmDefault; }

// Check the value of an "Authorization: Basic ..." header against the stored hash.
static bool checkBasicAuth(const String &header, const char *user) {
  if (!gAdmValid || !header.startsWith("Basic ")) return false;
  String b64 = header.substring(6);
  b64.trim();
  if (b64.length() > 256) return false;
  unsigned char dec[200];
  size_t olen = 0;
  if (mbedtls_base64_decode(dec, sizeof(dec) - 1, &olen, (const unsigned char *)b64.c_str(), b64.length()) != 0) return false;
  dec[olen] = 0;

  uint8_t h[32];
  sha256(dec, olen, h);
  if (gAuthCacheValid && ctEqual(h, gAuthCache, 32)) { memset(dec, 0, sizeof(dec)); return true; }
  if (gLockUntil && (int32_t)(millis() - gLockUntil) < 0) { memset(dec, 0, sizeof(dec)); return false; }

  char *colon = strchr((char *)dec, ':');
  bool ok = false;
  if (colon) {
    *colon = 0;
    if (strcmp((char *)dec, user) == 0) {
      uint8_t d[32];
      pbkdf2(String(colon + 1), gAdmSalt, sizeof(gAdmSalt), gAdmIter, d);
      ok = ctEqual(d, gAdmHash, 32);
      memset(d, 0, sizeof(d));
    }
  }
  memset(dec, 0, sizeof(dec));
  if (ok) {
    memcpy(gAuthCache, h, 32);
    gAuthCacheValid = true;
    gFailCount = 0;
    gLockUntil = 0;
  } else if (++gFailCount >= 5) {          // slow down guessing: 30 s lock after 5 failures
    gLockUntil = millis() + 30000;
    gFailCount = 0;
  }
  return ok;
}

}  // namespace sec
