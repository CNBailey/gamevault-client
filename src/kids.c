#include "kids.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#include "http_client.h"
#include "json.h"
#include "settings.h"

/* ---- SHA-256 (the PIN is kept hashed with a salt, never as typed) ------------------- */
static const uint32_t K[64] = {
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const unsigned char *p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = k + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
    uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

static void sha256_hex(const char *msg, char out[65]) {
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  size_t len = strlen(msg), i = 0;
  unsigned char buf[128];
  for (; i + 64 <= len; i += 64) sha256_block(h, (const unsigned char *)msg + i);
  size_t rest = len - i;
  memset(buf, 0, sizeof buf);
  memcpy(buf, msg + i, rest);
  buf[rest] = 0x80;
  size_t total = rest + 9 <= 64 ? 64 : 128;
  uint64_t bits = (uint64_t)len * 8;
  for (int j = 0; j < 8; j++) buf[total - 1 - j] = (unsigned char)(bits >> (8 * j));
  sha256_block(h, buf);
  if (total == 128) sha256_block(h, buf + 64);
  for (int j = 0; j < 8; j++) snprintf(out + 8 * j, 9, "%08x", h[j]);
}

/* ---- PIN, wrong-try limit ---------------------------------------------------------- */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int wrong;
static int64_t locked_until;

static void pin_hash(const char *salt, const char *pin, char out[65]) {
  char msg[96];
  snprintf(msg, sizeof msg, "gamevault-kids:%s:%s", salt, pin);
  sha256_hex(msg, out);
}

static void new_salt(char *out, size_t n) {
  unsigned char r[12];
  int fd = open("/dev/urandom", O_RDONLY);
  bool got = fd >= 0 && read(fd, r, sizeof r) == (ssize_t)sizeof r;
  if (fd >= 0) close(fd);
  if (!got) { srand((unsigned)now_ms() ^ (unsigned)getpid()); for (size_t i = 0; i < sizeof r; i++) r[i] = (unsigned char)rand(); }
  size_t o = 0;
  for (size_t i = 0; i < sizeof r && o + 3 <= n; i++) o += (size_t)snprintf(out + o, n - o, "%02x", r[i]);
}

static bool valid_pin(const char *pin) {
  if (!pin || strlen(pin) != 4) return false;
  for (int i = 0; i < 4; i++) if (pin[i] < '0' || pin[i] > '9') return false;
  return true;
}

int kids_age(void) { return settings_get().kids_age; }

bool kids_allows(int min_age) {
  int limit = kids_age();
  return !limit || (min_age >= 0 && min_age <= limit);
}

/* A reset code from the GameVault server's Settings page (one use, 30 minutes). */
static bool server_code_ok(const char *code) {
  settings_t s = settings_get();
  if (!s.server[0] || strlen(code) != 6) return false;
  char url[400], err[200];
  snprintf(url, sizeof url, "%s/api/v1/kids/check?code=%s", s.server, code);
  sbuf_t body;
  sbuf_init(&body);
  int status = 0;
  bool ok = false;
  if (!http_get_text(url, &body, &status, err, sizeof err)) {
    jval_t *v = json_parse(body.data);
    ok = json_bool(v, "ok", false);
    json_free(v);
  }
  sbuf_free(&body);
  return ok;
}

bool kids_unlock(const char *pin_or_code, char *err, size_t errlen) {
  const char *p = pin_or_code ? pin_or_code : "";
  pthread_mutex_lock(&lock);
  int64_t wait = locked_until - now_ms();
  pthread_mutex_unlock(&lock);
  if (wait > 0) {
    snprintf(err, errlen, "Too many wrong tries. Wait %d seconds.", (int)(wait / 1000) + 1);
    return false;
  }
  settings_t s = settings_get();
  bool ok = false;
  if (valid_pin(p) && s.kids_hash[0]) {
    char h[65];
    pin_hash(s.kids_salt, p, h);
    ok = !strcmp(h, s.kids_hash);
  } else if (strlen(p) == 6) {
    ok = server_code_ok(p);
  }
  pthread_mutex_lock(&lock);
  if (ok) wrong = 0;
  else if (++wrong >= 5) { wrong = 0; locked_until = now_ms() + 60000; }
  pthread_mutex_unlock(&lock);
  if (!ok) snprintf(err, errlen, strlen(p) == 6 ? "That reset code didn't work" : "Wrong PIN");
  return ok;
}

static void kids_json(http_res_t *res) {
  sbuf_t b;
  sbuf_init(&b);
  int age = kids_age();
  pthread_mutex_lock(&lock);
  int64_t wait = locked_until - now_ms();
  pthread_mutex_unlock(&lock);
  sbuf_puts(&b, "{");
  jw_kv_bool(&b, "on", age > 0, false);
  jw_kv_int(&b, "age", age, true);
  jw_kv_int(&b, "waitSeconds", wait > 0 ? wait / 1000 + 1 : 0, true);
  sbuf_puts(&b, "}");
  res_json(res, 200, &b);
}

bool kids_api(const http_req_t *req, http_res_t *res) {
  bool get = !strcmp(req->method, "GET"), post = !strcmp(req->method, "POST");
  if (get && !strcmp(req->path, "/api/kids")) { kids_json(res); return true; }
  if (!post || (strcmp(req->path, "/api/kids") && strcmp(req->path, "/api/kids/check"))) return false;

  jval_t *b = json_parse(req->body_len ? req->body : "{}");
  char err[120] = "";
  if (!b || b->type != J_OBJ) { json_free(b); res_error(res, 400, "Send a JSON object"); return true; }

  /* {pin} or {code}: is it right? (the app asks before opening Settings) */
  if (!strcmp(req->path, "/api/kids/check")) {
    const char *p = json_str(b, "pin", json_str(b, "code", ""));
    bool ok = kids_unlock(p, err, sizeof err);
    json_free(b);
    if (!ok) { res_error(res, 403, err); return true; }
    kids_json(res);
    return true;
  }

  /* Switch on {age, pin}; when on, change or switch off {currentPin | code, age (0 = off), pin?} */
  settings_t s = settings_get();
  int age = (int)json_num(b, "age", -1);
  const char *pin = json_str(b, "pin", "");
  if (s.kids_age > 0) {
    const char *current = json_str(b, "currentPin", json_str(b, "code", ""));
    if (!kids_unlock(current, err, sizeof err)) { json_free(b); res_error(res, 403, err); return true; }
  } else if (!valid_pin(pin)) {
    json_free(b);
    res_error(res, 400, "Choose a 4-digit PIN");
    return true;
  }
  if (age == 0) {
    s.kids_age = 0;
    s.kids_hash[0] = s.kids_salt[0] = 0;
    log_msg("Kids mode switched off");
  } else {
    if (age < 3 || age > 18) { json_free(b); res_error(res, 400, "The age limit must be between 3 and 18"); return true; }
    if (*pin) {
      if (!valid_pin(pin)) { json_free(b); res_error(res, 400, "The PIN must be 4 digits"); return true; }
      new_salt(s.kids_salt, sizeof s.kids_salt);
      pin_hash(s.kids_salt, pin, s.kids_hash);
    }
    s.kids_age = age;
    log_msg("Kids mode on: games rated %d and under", age);
  }
  json_free(b);
  settings_set(&s);
  kids_json(res);
  return true;
}
