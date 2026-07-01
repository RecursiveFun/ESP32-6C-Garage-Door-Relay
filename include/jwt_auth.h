#pragma once

#include <Arduino.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <time.h>
#include <ArduinoJson.h>

// Minimal HS256 JWT create/verify for ESP32 (no external JWT library).

static String jwtBase64UrlEncode(const uint8_t* data, size_t len) {
  size_t olen = 0;
  mbedtls_base64_encode(nullptr, 0, &olen, data, len);
  if (olen == 0) {
    return "";
  }

  uint8_t* buf = new uint8_t[olen + 1];
  if (!buf) {
    return "";
  }

  if (mbedtls_base64_encode(buf, olen, &olen, data, len) != 0) {
    delete[] buf;
    return "";
  }

  String out = String(reinterpret_cast<char*>(buf));
  delete[] buf;
  out.replace('+', '-');
  out.replace('/', '_');
  out.replace("=", "");
  return out;
}

static String jwtBase64UrlEncode(const String& input) {
  return jwtBase64UrlEncode(reinterpret_cast<const uint8_t*>(input.c_str()), input.length());
}

static bool jwtBase64UrlDecode(const String& input, uint8_t* out, size_t outMax, size_t* outLen) {
  String normalized = input;
  normalized.replace('-', '+');
  normalized.replace('_', '/');
  while (normalized.length() % 4 != 0) {
    normalized += '=';
  }

  size_t olen = 0;
  if (mbedtls_base64_decode(nullptr, 0, &olen,
                            reinterpret_cast<const uint8_t*>(normalized.c_str()),
                            normalized.length()) != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) {
    return false;
  }
  if (olen > outMax) {
    return false;
  }

  return mbedtls_base64_decode(out, outMax, outLen,
                               reinterpret_cast<const uint8_t*>(normalized.c_str()),
                               normalized.length()) == 0;
}

static bool jwtHmacSha256(const char* secret, const char* message, size_t messageLen, uint8_t out[32]) {
  const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (!info) {
    return false;
  }

  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  if (mbedtls_md_setup(&ctx, info, 1) != 0) {
    mbedtls_md_free(&ctx);
    return false;
  }

  bool ok = mbedtls_md_hmac_starts(&ctx, reinterpret_cast<const uint8_t*>(secret), strlen(secret)) == 0
            && mbedtls_md_hmac_update(&ctx, reinterpret_cast<const uint8_t*>(message), messageLen) == 0
            && mbedtls_md_hmac_finish(&ctx, out) == 0;

  mbedtls_md_free(&ctx);
  return ok;
}

static bool jwtSecureCompare(const uint8_t* a, const uint8_t* b, size_t len) {
  uint8_t diff = 0;
  for (size_t i = 0; i < len; i++) {
    diff |= a[i] ^ b[i];
  }
  return diff == 0;
}

static bool jwtClockReady(time_t now) {
  return now >= 1704067200;  // 2024-01-01 — NTP must be synced
}

inline bool jwtCreate(String& out, const char* secret, time_t now, unsigned long expirySec) {
  if (!jwtClockReady(now)) {
    return false;
  }

  const char* header = "{\"alg\":\"HS256\",\"typ\":\"JWT\"}";
  String payload = String("{\"sub\":\"garage\",\"iat\":") + now
                     + ",\"exp\":" + (now + static_cast<time_t>(expirySec)) + "}";

  String headerB64 = jwtBase64UrlEncode(String(header));
  String payloadB64 = jwtBase64UrlEncode(payload);
  if (headerB64.isEmpty() || payloadB64.isEmpty()) {
    return false;
  }

  String signingInput = headerB64 + "." + payloadB64;
  uint8_t signature[32];
  if (!jwtHmacSha256(secret, signingInput.c_str(), signingInput.length(), signature)) {
    return false;
  }

  String sigB64 = jwtBase64UrlEncode(signature, sizeof(signature));
  if (sigB64.isEmpty()) {
    return false;
  }

  out = signingInput + "." + sigB64;
  return true;
}

inline bool jwtVerify(const String& token, const char* secret, time_t now) {
  if (!jwtClockReady(now)) {
    return false;
  }

  int firstDot = token.indexOf('.');
  int secondDot = token.indexOf('.', firstDot + 1);
  if (firstDot < 0 || secondDot < 0) {
    return false;
  }

  String signingInput = token.substring(0, secondDot);
  String sigPart = token.substring(secondDot + 1);
  String payloadPart = token.substring(firstDot + 1, secondDot);

  uint8_t expectedSig[32];
  if (!jwtHmacSha256(secret, signingInput.c_str(), signingInput.length(), expectedSig)) {
    return false;
  }

  uint8_t providedSig[48];
  size_t providedLen = 0;
  if (!jwtBase64UrlDecode(sigPart, providedSig, sizeof(providedSig), &providedLen) || providedLen != 32) {
    return false;
  }
  if (!jwtSecureCompare(expectedSig, providedSig, 32)) {
    return false;
  }

  uint8_t payloadBuf[192];
  size_t payloadLen = 0;
  if (!jwtBase64UrlDecode(payloadPart, payloadBuf, sizeof(payloadBuf) - 1, &payloadLen)) {
    return false;
  }
  payloadBuf[payloadLen] = '\0';

  JsonDocument doc;
  if (deserializeJson(doc, reinterpret_cast<char*>(payloadBuf))) {
    return false;
  }

  if (!doc["exp"].is<time_t>() && !doc["exp"].is<long>() && !doc["exp"].is<int>()) {
    return false;
  }

  time_t exp = doc["exp"].as<time_t>();
  return now <= exp;
}
