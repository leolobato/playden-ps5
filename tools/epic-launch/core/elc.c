/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "elc.h"

enum { ELC_PS5_CHAIN_ARGS_MAX = 512 };

void ElcWipe(void* ptr, size_t size) {
  volatile uint8_t* p = (volatile uint8_t*)ptr;
  while (size--) *p++ = 0;
}

void ElcWipeSession(ElcSession* s) {
  if (s) ElcWipe(s, sizeof(*s));
}

void ElcWipeRefresh(ElcRefreshAnswer* r) {
  if (r) ElcWipe(r, sizeof(*r));
}

static size_t StrLen(const char* s) {
  size_t n = 0;
  while (s && s[n]) ++n;
  return n;
}

static char LowerChar(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static int StrEq(const char* a, const char* b) {
  size_t i = 0;
  while (a[i] && b[i]) {
    if (a[i] != b[i]) return 0;
    ++i;
  }
  return a[i] == b[i];
}

static int SliceEq(const char* a, size_t an, const char* lit) {
  size_t ln = StrLen(lit);
  if (an != ln) return 0;
  for (size_t i = 0; i < an; ++i) {
    if (a[i] != lit[i]) return 0;
  }
  return 1;
}

static int CopyStr(char* dst, size_t cap, const char* src, size_t len) {
  if (len + 1 > cap) return 0;
  for (size_t i = 0; i < len; ++i) dst[i] = src[i];
  dst[len] = 0;
  return 1;
}

static int AppendStr(char* dst, size_t cap, size_t* at, const char* src) {
  size_t n = StrLen(src);
  if (*at + n + 1 > cap) return 0;
  for (size_t i = 0; i < n; ++i) dst[*at + i] = src[i];
  *at += n;
  dst[*at] = 0;
  return 1;
}

static int AppendChar(char* dst, size_t cap, size_t* at, char c) {
  if (*at + 2 > cap) return 0;
  dst[*at] = c;
  *at += 1;
  dst[*at] = 0;
  return 1;
}

static int AppendU64(char* dst, size_t cap, size_t* at, uint64_t val) {
  char rev[24];
  size_t n = 0;
  do {
    rev[n++] = (char)('0' + (val % 10u));
    val /= 10u;
  } while (val != 0);
  if (*at + n + 1 > cap) return 0;
  while (n--) dst[(*at)++] = rev[n];
  dst[*at] = 0;
  return 1;
}

static int AppendI64(char* dst, size_t cap, size_t* at, int64_t val) {
  if (val < 0) {
    if (!AppendChar(dst, cap, at, '-')) return 0;
    return AppendU64(dst, cap, at, (uint64_t)(-(val + 1)) + 1u);
  }
  return AppendU64(dst, cap, at, (uint64_t)val);
}

static int IsLowerHexN(const char* s, size_t len, size_t expected) {
  if (len != expected) return 0;
  for (size_t i = 0; i < len; ++i) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
  }
  return 1;
}

static int ValidTokenChars(const char* s, size_t len, size_t max_len) {
  if (len == 0 || len > max_len) return 0;
  for (size_t i = 0; i < len; ++i) {
    if (s[i] <= ' ' || s[i] > '~') return 0;
  }
  return 1;
}

static int ValidNoControl(const char* s, size_t len, size_t max_len) {
  if (len == 0 || len > max_len) return 0;
  for (size_t i = 0; i < len; ++i) {
    uint8_t u = (uint8_t)s[i];
    if (u < 0x20u || u == 0x7fu) return 0;
  }
  return 1;
}

/* Validates a relative path (may be empty if `allow_empty`, no leading slash, no `:` drive, no `.` or `..` segments). */
static int CopyCleanRelative(char* dst, size_t cap, const char* src, size_t len, int allow_empty) {
  if (len == 0) {
    if (!allow_empty) return 0;
    dst[0] = 0;
    return 1;
  }
  if (len + 1 > cap || src[0] == '/' || src[0] == '\\') return 0;
  size_t w = 0;
  size_t seg_start = 0;
  for (size_t i = 0; i <= len; ++i) {
    int sep = (i == len) || src[i] == '/' || src[i] == '\\';
    if (!sep) {
      uint8_t u = (uint8_t)src[i];
      if (u < 0x20u || u == 0x7fu || src[i] == ':') return 0;
      dst[w++] = src[i];
    } else {
      size_t seg_len = w - seg_start;
      if (seg_len == 0) return 0;
      if (seg_len == 1 && dst[seg_start] == '.') return 0;
      if (seg_len == 2 && dst[seg_start] == '.' && dst[seg_start + 1] == '.') return 0;
      if (i < len) {
        dst[w++] = '\\';
        seg_start = w;
      }
    }
  }
  dst[w] = 0;
  return w > 0;
}

static int ParseU64Slice(const char* s, size_t len, uint64_t* out) {
  if (len == 0) return 0;
  uint64_t v = 0;
  for (size_t i = 0; i < len; ++i) {
    if (s[i] < '0' || s[i] > '9') return 0;
    uint64_t d = (uint64_t)(s[i] - '0');
    if (v > (UINT64_MAX - d) / 10u) return 0;
    v = v * 10u + d;
  }
  *out = v;
  return 1;
}

static int ParseI64Slice(const char* s, size_t len, int64_t* out) {
  if (len == 0) return 0;
  int neg = 0;
  size_t i = 0;
  if (s[0] == '-') {
    neg = 1;
    i = 1;
  }
  uint64_t u = 0;
  if (!ParseU64Slice(s + i, len - i, &u)) return 0;
  if (neg) {
    if (u > (uint64_t)INT64_MAX + 1u) return 0;
    *out = u == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(int64_t)u;
  } else {
    if (u > (uint64_t)INT64_MAX) return 0;
    *out = (int64_t)u;
  }
  return 1;
}

uint32_t ElcCrc32(const void* data, size_t size) {
  const uint8_t* b = (const uint8_t*)data;
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < size; ++i) {
    crc ^= b[i];
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

void ElcDefaultClientConfig(ElcClientConfig* out) {
  ElcWipe(out, sizeof(*out));
  size_t at = 0;
  AppendStr(out->launcher_id, sizeof(out->launcher_id), &at, "34a02cf8f4414e29b15921876da36f9a");
  at = 0;
  AppendStr(out->launcher_secret, sizeof(out->launcher_secret), &at, "daafbccc737745039dffe53d94fc76cf");
  at = 0;
  AppendStr(out->egl_version, sizeof(out->egl_version), &at, "15.18.2-29993784+++Portal+Release-Live");
  at = 0;
  AppendStr(out->account_host, sizeof(out->account_host), &at, "account-public-service-prod03.ol.epicgames.com");
  at = 0;
  AppendStr(out->launcher_host, sizeof(out->launcher_host), &at, "launcher-public-service-prod06.ol.epicgames.com");
  at = 0;
  AppendStr(out->ecommerce_host, sizeof(out->ecommerce_host), &at,
            "ecommerceintegration-public-service-ecomprod02.ol.epicgames.com");
}

/* Minimal top-level JSON field scanner (for flat OAuth / config objects). */
static size_t SkipJsonWs(const char* j, size_t n, size_t i) {
  while (i < n && (j[i] == ' ' || j[i] == '\t' || j[i] == '\r' || j[i] == '\n')) ++i;
  return i;
}

static int HexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int ReadJsonStringAt(const char* j, size_t n, size_t* pos, char* out, size_t cap) {
  size_t i = SkipJsonWs(j, n, *pos);
  if (i >= n || j[i] != '"') return 0;
  ++i;
  size_t w = 0;
  while (i < n) {
    uint8_t c = (uint8_t)j[i++];
    if (c == '"') {
      if (out && cap > 0) out[w] = 0;
      *pos = i;
      return 1;
    }
    if (c < 0x20u) return 0;
    if (c == '\\') {
      if (i >= n) return 0;
      char e = j[i++];
      char ch = 0;
      if (e == '"' || e == '\\' || e == '/') ch = e;
      else if (e == 'b') ch = '\b';
      else if (e == 'f') ch = '\f';
      else if (e == 'n') ch = '\n';
      else if (e == 'r') ch = '\r';
      else if (e == 't') ch = '\t';
      else if (e == 'u') {
        if (i + 4 > n) return 0;
        int h0 = HexVal(j[i]), h1 = HexVal(j[i + 1]), h2 = HexVal(j[i + 2]), h3 = HexVal(j[i + 3]);
        if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return 0;
        i += 4;
        uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 6 <= n && j[i] == '\\' && j[i + 1] == 'u') {
          int l0 = HexVal(j[i + 2]), l1 = HexVal(j[i + 3]), l2 = HexVal(j[i + 4]), l3 = HexVal(j[i + 5]);
          if (l0 < 0 || l1 < 0 || l2 < 0 || l3 < 0) return 0;
          uint32_t lo = (uint32_t)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
          if (lo < 0xDC00u || lo > 0xDFFFu) return 0;
          i += 6;
          cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
        }
        uint8_t utf[4];
        size_t un = 0;
        if (cp < 0x80u) utf[un++] = (uint8_t)cp;
        else if (cp < 0x800u) {
          utf[un++] = (uint8_t)(0xC0u | (cp >> 6));
          utf[un++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
          utf[un++] = (uint8_t)(0xE0u | (cp >> 12));
          utf[un++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
          utf[un++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        } else {
          utf[un++] = (uint8_t)(0xF0u | (cp >> 18));
          utf[un++] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
          utf[un++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
          utf[un++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        }
        if (out) {
          if (w + un + 1 > cap) return 0;
          for (size_t k = 0; k < un; ++k) out[w++] = (char)utf[k];
        }
        continue;
      } else {
        return 0;
      }
      c = (uint8_t)ch;
    }
    if (out) {
      if (w + 2 > cap) return 0;
      out[w++] = (char)c;
    }
  }
  return 0;
}

static int SkipJsonAny(const char* j, size_t n, size_t* pos, int depth) {
  if (depth > 16) return 0;
  size_t i = SkipJsonWs(j, n, *pos);
  if (i >= n) return 0;
  if (j[i] == '"') {
    *pos = i;
    return ReadJsonStringAt(j, n, pos, 0, 0);
  }
  if (j[i] == '{') {
    ++i;
    i = SkipJsonWs(j, n, i);
    if (i < n && j[i] == '}') {
      *pos = i + 1;
      return 1;
    }
    for (;;) {
      *pos = i;
      if (!ReadJsonStringAt(j, n, pos, 0, 0)) return 0;
      i = SkipJsonWs(j, n, *pos);
      if (i >= n || j[i] != ':') return 0;
      *pos = i + 1;
      if (!SkipJsonAny(j, n, pos, depth + 1)) return 0;
      i = SkipJsonWs(j, n, *pos);
      if (i < n && j[i] == '}') {
        *pos = i + 1;
        return 1;
      }
      if (i >= n || j[i] != ',') return 0;
      i = i + 1;
    }
  }
  if (j[i] == '[') {
    ++i;
    i = SkipJsonWs(j, n, i);
    if (i < n && j[i] == ']') {
      *pos = i + 1;
      return 1;
    }
    for (;;) {
      *pos = i;
      if (!SkipJsonAny(j, n, pos, depth + 1)) return 0;
      i = SkipJsonWs(j, n, *pos);
      if (i < n && j[i] == ']') {
        *pos = i + 1;
        return 1;
      }
      if (i >= n || j[i] != ',') return 0;
      i = i + 1;
    }
  }
  size_t start = i;
  while (i < n && j[i] != ',' && j[i] != '}' && j[i] != ']' && j[i] != ' ' && j[i] != '\t' && j[i] != '\r' &&
         j[i] != '\n') {
    ++i;
  }
  if (i == start) return 0;
  *pos = i;
  return 1;
}

int ElcMergeClientConfigJson(const char* json, size_t size, ElcClientConfig* cfg) {
  if (!json || !cfg || size == 0 || size > 16384) return 0;
  size_t pos = SkipJsonWs(json, size, 0);
  if (pos >= size || json[pos] != '{') return 0;
  ++pos;
  pos = SkipJsonWs(json, size, pos);
  if (pos < size && json[pos] == '}') return 0;

  int has_format = 0, has_id = 0, has_sec = 0, has_ver = 0;
  char lid[ELC_MAX_ID] = {0};
  char lsec[ELC_MAX_ID] = {0};
  char ver[ELC_MAX_ID] = {0};

  for (;;) {
    char key[64] = {0};
    if (!ReadJsonStringAt(json, size, &pos, key, sizeof(key))) goto fail;
    pos = SkipJsonWs(json, size, pos);
    if (pos >= size || json[pos] != ':') goto fail;
    ++pos;
    pos = SkipJsonWs(json, size, pos);

    if (StrEq(key, "format")) {
      size_t start = pos;
      if (!SkipJsonAny(json, size, &pos, 0)) goto fail;
      uint64_t f = 0;
      if (!ParseU64Slice(json + start, pos - start, &f) || f != 1) goto fail;
      has_format = 1;
    } else if (StrEq(key, "launcher_client_id")) {
      if (pos < size && json[pos] == 'n') {
        if (!SkipJsonAny(json, size, &pos, 0)) goto fail;
      } else {
        if (!ReadJsonStringAt(json, size, &pos, lid, sizeof(lid)) || !ValidTokenChars(lid, StrLen(lid), 120)) goto fail;
        for (size_t k = 0; lid[k]; ++k) {
          if (lid[k] == ':') goto fail;
        }
        has_id = 1;
      }
    } else if (StrEq(key, "launcher_client_secret")) {
      if (pos < size && json[pos] == 'n') {
        if (!SkipJsonAny(json, size, &pos, 0)) goto fail;
      } else {
        if (!ReadJsonStringAt(json, size, &pos, lsec, sizeof(lsec)) || !ValidTokenChars(lsec, StrLen(lsec), 120))
          goto fail;
        has_sec = 1;
      }
    } else if (StrEq(key, "egl_version")) {
      if (pos < size && json[pos] == 'n') {
        if (!SkipJsonAny(json, size, &pos, 0)) goto fail;
      } else {
        if (!ReadJsonStringAt(json, size, &pos, ver, sizeof(ver)) || !ValidNoControl(ver, StrLen(ver), 120)) goto fail;
        has_ver = 1;
      }
    } else {
      if (!SkipJsonAny(json, size, &pos, 0)) goto fail;
    }

    pos = SkipJsonWs(json, size, pos);
    if (pos < size && json[pos] == '}') {
      ++pos;
      break;
    }
    if (pos >= size || json[pos] != ',') goto fail;
    ++pos;
  }

  if (!has_format || has_id != has_sec) goto fail;
  if (has_id) {
    CopyStr(cfg->launcher_id, sizeof(cfg->launcher_id), lid, StrLen(lid));
    CopyStr(cfg->launcher_secret, sizeof(cfg->launcher_secret), lsec, StrLen(lsec));
  }
  if (has_ver) CopyStr(cfg->egl_version, sizeof(cfg->egl_version), ver, StrLen(ver));
  ElcWipe(lsec, sizeof(lsec));
  return 1;

fail:
  ElcWipe(lsec, sizeof(lsec));
  return 0;
}

int ElcParseLaunchConfig(const char* text, size_t size, ElcLaunchConfig* out) {
  if (!text || !out || size == 0) return 0;
  ElcWipe(out, sizeof(*out));
  out->can_run_offline = 1;
  size_t la = 0;
  AppendStr(out->locale, sizeof(out->locale), &la, "en");

  int seen_format = 0;
  size_t at = 0;
  while (at < size) {
    size_t end = at;
    while (end < size && text[end] != '\n') ++end;
    size_t len = end - at;
    if (len > 0 && text[at + len - 1] == '\r') --len;
    const char* line = text + at;
    at = end < size ? end + 1 : size;
    if (len == 0) continue;

    size_t eq = 0;
    while (eq < len && line[eq] != '=') ++eq;
    if (eq == len) return 0;
    const char* k = line;
    size_t kn = eq;
    const char* v = line + eq + 1;
    size_t vn = len - eq - 1;
    for (size_t i = 0; i < vn; ++i) {
      uint8_t u = (uint8_t)v[i];
      if (u < 0x20u || u == 0x7fu) return 0;
    }

    if (SliceEq(k, kn, "format")) {
      if (!SliceEq(v, vn, "1")) return 0;
      seen_format = 1;
    } else if (SliceEq(k, kn, "executable")) {
      if (!CopyStr(out->executable, sizeof(out->executable), v, vn)) return 0;
    } else if (SliceEq(k, kn, "working_directory")) {
      if (!CopyStr(out->working_directory, sizeof(out->working_directory), v, vn)) return 0;
    } else if (SliceEq(k, kn, "executable_rel")) {
      if (!CopyCleanRelative(out->executable_rel, sizeof(out->executable_rel), v, vn, 0)) return 0;
    } else if (SliceEq(k, kn, "working_directory_rel")) {
      if (!CopyCleanRelative(out->working_directory_rel, sizeof(out->working_directory_rel), v, vn, 1)) return 0;
    } else if (SliceEq(k, kn, "arguments")) {
      if (!CopyStr(out->arguments, sizeof(out->arguments), v, vn)) return 0;
    } else if (SliceEq(k, kn, "app_name")) {
      if (!CopyStr(out->app_name, sizeof(out->app_name), v, vn)) return 0;
    } else if (SliceEq(k, kn, "namespace_id")) {
      if (!CopyStr(out->namespace_id, sizeof(out->namespace_id), v, vn)) return 0;
    } else if (SliceEq(k, kn, "catalog_item_id")) {
      if (!IsLowerHexN(v, vn, 32) || !CopyStr(out->catalog_item_id, sizeof(out->catalog_item_id), v, vn)) return 0;
    } else if (SliceEq(k, kn, "deployment_id")) {
      if (!CopyStr(out->deployment_id, sizeof(out->deployment_id), v, vn)) return 0;
    } else if (SliceEq(k, kn, "locale")) {
      if (vn > 0 && !CopyStr(out->locale, sizeof(out->locale), v, vn)) return 0;
    } else if (SliceEq(k, kn, "session_path")) {
      if (!CopyStr(out->session_path, sizeof(out->session_path), v, vn)) return 0;
    } else if (SliceEq(k, kn, "config_path")) {
      if (!CopyStr(out->config_path, sizeof(out->config_path), v, vn)) return 0;
    } else if (SliceEq(k, kn, "installed_account_id")) {
      if (vn > 0 && (!IsLowerHexN(v, vn, 32) || !CopyStr(out->installed_account_id, sizeof(out->installed_account_id), v, vn)))
        return 0;
    } else if (SliceEq(k, kn, "selected_dlc")) {
      size_t p = 0;
      while (p < vn) {
        size_t c = p;
        while (c < vn && v[c] != ',') ++c;
        if (c > p) {
          if (out->selected_dlc_count >= ELC_MAX_DLC || !IsLowerHexN(v + p, c - p, 32)) return 0;
          CopyStr(out->selected_dlc[out->selected_dlc_count++], 33, v + p, 32);
        }
        p = c < vn ? c + 1 : vn;
      }
    } else if (SliceEq(k, kn, "can_run_offline")) {
      if (SliceEq(v, vn, "0")) out->can_run_offline = 0;
      else if (SliceEq(v, vn, "1")) out->can_run_offline = 1;
      else return 0;
    } else if (SliceEq(k, kn, "ownership_token")) {
      if (SliceEq(v, vn, "0")) out->ownership_token = 0;
      else if (SliceEq(v, vn, "1")) out->ownership_token = 1;
      else return 0;
    }
  }
  return seen_format && (out->executable[0] || out->executable_rel[0]) && out->app_name[0] && out->namespace_id[0] &&
         out->catalog_item_id[0] && out->session_path[0];
}

int ElcResolveRelativePaths(ElcLaunchConfig* cfg, const char* launcher_module_utf8) {
  if (!cfg) return 0;
  if (cfg->executable[0]) return 1;
  if (!cfg->executable_rel[0] || !launcher_module_utf8 || !launcher_module_utf8[0]) return 0;

  char norm[ELC_MAX_PATH];
  size_t n = StrLen(launcher_module_utf8);
  if (n >= sizeof(norm)) return 0;
  for (size_t i = 0; i < n; ++i) norm[i] = (launcher_module_utf8[i] == '/') ? '\\' : launcher_module_utf8[i];
  norm[n] = 0;

  /* Strip trailing `\epic-launch.exe` (or any filename), then trailing `\.playden-epic` if present. */
  size_t slash = n;
  while (slash > 0 && norm[slash - 1] != '\\') --slash;
  if (slash <= 1) return 0;
  size_t dir_end = slash - 1;
  const char dot_folder[] = "\\.playden-epic";
  size_t df_len = sizeof(dot_folder) - 1;
  if (dir_end > df_len) {
    int match = 1;
    for (size_t i = 0; i < df_len; ++i) {
      if (LowerChar(norm[dir_end - df_len + i]) != dot_folder[i]) {
        match = 0;
        break;
      }
    }
    if (match) dir_end -= df_len;
  }
  norm[dir_end] = 0;

  size_t at = 0;
  if (!AppendStr(cfg->executable, sizeof(cfg->executable), &at, norm) ||
      !AppendChar(cfg->executable, sizeof(cfg->executable), &at, '\\') ||
      !AppendStr(cfg->executable, sizeof(cfg->executable), &at, cfg->executable_rel)) {
    cfg->executable[0] = 0;
    return 0;
  }

  at = 0;
  if (!AppendStr(cfg->working_directory, sizeof(cfg->working_directory), &at, norm)) {
    cfg->executable[0] = 0;
    cfg->working_directory[0] = 0;
    return 0;
  }
  if (cfg->working_directory_rel[0]) {
    if (!AppendChar(cfg->working_directory, sizeof(cfg->working_directory), &at, '\\') ||
        !AppendStr(cfg->working_directory, sizeof(cfg->working_directory), &at, cfg->working_directory_rel)) {
      cfg->executable[0] = 0;
      cfg->working_directory[0] = 0;
      return 0;
    }
  }
  return 1;
}

int ElcParseSession(const char* text, size_t size, ElcSession* out) {
  if (!text || !out || size <= 15 || size > 16384 || text[size - 1] != '\n') return 0;
  const size_t crc_pos = size - 15;
  if (text[crc_pos - 1] != '\n' || !SliceEq(text + crc_pos, 6, "crc32=") || !IsLowerHexN(text + crc_pos + 6, 8, 8)) {
    return 0;
  }
  uint32_t expected_crc = 0;
  for (int i = 0; i < 8; ++i) expected_crc = (expected_crc << 4) | (uint32_t)HexVal(text[crc_pos + 6 + i]);
  if (ElcCrc32(text, crc_pos) != expected_crc) return 0;

  ElcSession s;
  ElcWipe(&s, sizeof(s));
  int f_fmt = 0, f_acc = 0, f_name = 0, f_tok = 0, f_exp = 0, f_gen = 0, f_kept = 0;

  size_t at = 0;
  while (at < crc_pos) {
    size_t nl = at;
    while (nl < crc_pos && text[nl] != '\n') ++nl;
    if (nl >= crc_pos) goto bad;
    size_t eq = at;
    while (eq < nl && text[eq] != '=') ++eq;
    if (eq >= nl) goto bad;
    const char* k = text + at;
    size_t kn = eq - at;
    const char* v = text + eq + 1;
    size_t vn = nl - eq - 1;
    at = nl + 1;

    if (SliceEq(k, kn, "format")) {
      if (f_fmt || !SliceEq(v, vn, "1")) goto bad;
      f_fmt = 1;
    } else if (SliceEq(k, kn, "account_id")) {
      if (f_acc || !IsLowerHexN(v, vn, 32) || !CopyStr(s.account_id, sizeof(s.account_id), v, vn)) goto bad;
      f_acc = 1;
    } else if (SliceEq(k, kn, "display_name")) {
      if (f_name || !ValidNoControl(v, vn, ELC_MAX_NAME - 1) || !CopyStr(s.display_name, sizeof(s.display_name), v, vn))
        goto bad;
      f_name = 1;
    } else if (SliceEq(k, kn, "refresh_token")) {
      if (f_tok || !ValidTokenChars(v, vn, ELC_MAX_TOKEN) || !CopyStr(s.refresh_token, sizeof(s.refresh_token), v, vn))
        goto bad;
      f_tok = 1;
    } else if (SliceEq(k, kn, "refresh_expires_at")) {
      if (f_exp || !ParseI64Slice(v, vn, &s.refresh_expires_at) || s.refresh_expires_at <= 0) goto bad;
      f_exp = 1;
    } else if (SliceEq(k, kn, "generation")) {
      if (f_gen || !ParseU64Slice(v, vn, &s.generation) || s.generation < 1) goto bad;
      f_gen = 1;
    } else if (SliceEq(k, kn, "kept")) {
      if (f_kept || (!SliceEq(v, vn, "0") && !SliceEq(v, vn, "1"))) goto bad;
      s.kept = (v[0] == '1');
      f_kept = 1;
    } else {
      goto bad;
    }
  }
  if (!f_fmt || !f_acc || !f_name || !f_tok || !f_exp || !f_gen || !f_kept) goto bad;
  *out = s;
  ElcWipe(&s, sizeof(s));
  return 1;

bad:
  ElcWipe(&s, sizeof(s));
  return 0;
}

size_t ElcRenderSession(const ElcSession* s, char* out, size_t cap) {
  if (!s || !out || !IsLowerHexN(s->account_id, StrLen(s->account_id), 32) ||
      !ValidNoControl(s->display_name, StrLen(s->display_name), ELC_MAX_NAME - 1) ||
      !ValidTokenChars(s->refresh_token, StrLen(s->refresh_token), ELC_MAX_TOKEN) || s->refresh_expires_at <= 0 ||
      s->generation < 1) {
    return 0;
  }
  size_t at = 0;
  if (!AppendStr(out, cap, &at, "format=1\naccount_id=") || !AppendStr(out, cap, &at, s->account_id) ||
      !AppendStr(out, cap, &at, "\ndisplay_name=") || !AppendStr(out, cap, &at, s->display_name) ||
      !AppendStr(out, cap, &at, "\nrefresh_token=") || !AppendStr(out, cap, &at, s->refresh_token) ||
      !AppendStr(out, cap, &at, "\nrefresh_expires_at=") || !AppendI64(out, cap, &at, s->refresh_expires_at) ||
      !AppendStr(out, cap, &at, "\ngeneration=") || !AppendU64(out, cap, &at, s->generation) ||
      !AppendStr(out, cap, &at, s->kept ? "\nkept=1\n" : "\nkept=0\n")) {
    ElcWipe(out, cap);
    return 0;
  }
  uint32_t crc = ElcCrc32(out, at);
  static const char hex[] = "0123456789abcdef";
  char tail[16] = {'c', 'r', 'c', '3', '2', '='};
  for (int i = 0; i < 8; ++i) tail[6 + i] = hex[(crc >> (28 - i * 4)) & 0x0fu];
  tail[14] = '\n';
  tail[15] = 0;
  if (!AppendStr(out, cap, &at, tail)) {
    ElcWipe(out, cap);
    return 0;
  }
  return at;
}

size_t ElcBuildBasicAuthHeader(const char* id, const char* secret, char* out, size_t cap) {
  static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  uint8_t raw[300];
  size_t ilen = StrLen(id), slen = StrLen(secret);
  if (ilen == 0 || slen == 0 || ilen + 1 + slen > sizeof(raw)) return 0;
  size_t n = 0;
  for (size_t i = 0; i < ilen; ++i) raw[n++] = (uint8_t)id[i];
  raw[n++] = ':';
  for (size_t i = 0; i < slen; ++i) raw[n++] = (uint8_t)secret[i];

  size_t at = 0;
  if (!AppendStr(out, cap, &at, "Authorization: Basic ")) {
    ElcWipe(raw, sizeof(raw));
    return 0;
  }
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = ((uint32_t)raw[i] << 16) | (i + 1 < n ? ((uint32_t)raw[i + 1] << 8) : 0u) |
                 (i + 2 < n ? (uint32_t)raw[i + 2] : 0u);
    char q[5] = {
        b64[(v >> 18) & 0x3fu],
        b64[(v >> 12) & 0x3fu],
        i + 1 < n ? b64[(v >> 6) & 0x3fu] : '=',
        i + 2 < n ? b64[v & 0x3fu] : '=',
        0,
    };
    if (!AppendStr(out, cap, &at, q)) {
      ElcWipe(raw, sizeof(raw));
      ElcWipe(out, cap);
      return 0;
    }
  }
  ElcWipe(raw, sizeof(raw));
  if (!AppendStr(out, cap, &at, "\r\n")) {
    ElcWipe(out, cap);
    return 0;
  }
  return at;
}

size_t ElcBuildRefreshForm(const char* refresh_token, char* out, size_t cap) {
  static const char hex[] = "0123456789ABCDEF";
  size_t at = 0;
  if (!AppendStr(out, cap, &at, "grant_type=refresh_token&refresh_token=")) return 0;
  for (size_t i = 0; refresh_token[i]; ++i) {
    char c = refresh_token[i];
    int unres = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                c == '_' || c == '~';
    if (unres) {
      if (!AppendChar(out, cap, &at, c)) {
        ElcWipe(out, cap);
        return 0;
      }
    } else {
      uint8_t u = (uint8_t)c;
      char esc[4] = {'%', hex[u >> 4], hex[u & 0x0fu], 0};
      if (!AppendStr(out, cap, &at, esc)) {
        ElcWipe(out, cap);
        return 0;
      }
    }
  }
  if (!AppendStr(out, cap, &at, "&token_type=eg1")) {
    ElcWipe(out, cap);
    return 0;
  }
  return at;
}

void ElcParseRefreshJson(const char* json, size_t size, ElcRefreshAnswer* out) {
  ElcWipe(out, sizeof(*out));
  out->refresh_expires = 28800u;
  if (!json || size == 0) return;
  size_t pos = SkipJsonWs(json, size, 0);
  if (pos >= size || json[pos] != '{') return;
  ++pos;
  pos = SkipJsonWs(json, size, pos);
  if (pos < size && json[pos] == '}') return;

  for (;;) {
    char key[64] = {0};
    if (!ReadJsonStringAt(json, size, &pos, key, sizeof(key))) return;
    pos = SkipJsonWs(json, size, pos);
    if (pos >= size || json[pos] != ':') return;
    ++pos;
    pos = SkipJsonWs(json, size, pos);

    if (StrEq(key, "access_token") && pos < size && json[pos] == '"') {
      if (!ReadJsonStringAt(json, size, &pos, out->access_token, sizeof(out->access_token))) return;
    } else if (StrEq(key, "refresh_token") && pos < size && json[pos] == '"') {
      if (!ReadJsonStringAt(json, size, &pos, out->refresh_token, sizeof(out->refresh_token))) return;
    } else if (StrEq(key, "account_id") && pos < size && json[pos] == '"') {
      if (!ReadJsonStringAt(json, size, &pos, out->account_id, sizeof(out->account_id))) return;
    } else if (StrEq(key, "displayName") && pos < size && json[pos] == '"') {
      if (!ReadJsonStringAt(json, size, &pos, out->display_name, sizeof(out->display_name))) return;
    } else if (StrEq(key, "errorCode") && pos < size && json[pos] == '"') {
      if (!ReadJsonStringAt(json, size, &pos, out->error_code, sizeof(out->error_code))) return;
    } else if (StrEq(key, "refresh_expires") && pos < size && json[pos] >= '0' && json[pos] <= '9') {
      size_t start = pos;
      if (!SkipJsonAny(json, size, &pos, 0)) return;
      uint64_t sec = 0;
      if (ParseU64Slice(json + start, pos - start, &sec)) {
        if (sec < 60u) sec = 60u;
        if (sec > 365u * 86400u) sec = 365u * 86400u;
        out->refresh_expires = (uint32_t)sec;
      }
    } else {
      if (!SkipJsonAny(json, size, &pos, 0)) return;
    }

    pos = SkipJsonWs(json, size, pos);
    if (pos < size && json[pos] == '}') break;
    if (pos >= size || json[pos] != ',') return;
    ++pos;
  }

  if (StrEq(out->error_code, "errors.com.epicgames.oauth.corrective_action_required")) {
    out->corrective_action = 1;
  }
  if (ValidTokenChars(out->access_token, StrLen(out->access_token), ELC_MAX_ACCESS_TOKEN) &&
      ValidTokenChars(out->refresh_token, StrLen(out->refresh_token), ELC_MAX_TOKEN) &&
      IsLowerHexN(out->account_id, StrLen(out->account_id), 32)) {
    /* An answer without displayName leaves it empty: the caller keeps the stored name, as Playden's Session does. */
    out->ok = 1;
  }
}

int ElcParseExchangeJson(const char* json, size_t size, char* code_out, size_t code_cap) {
  if (!json || !code_out || code_cap < 2) return 0;
  code_out[0] = 0;
  size_t pos = SkipJsonWs(json, size, 0);
  if (pos >= size || json[pos] != '{') return 0;
  ++pos;
  pos = SkipJsonWs(json, size, pos);
  if (pos < size && json[pos] == '}') return 0;

  for (;;) {
    char key[64] = {0};
    if (!ReadJsonStringAt(json, size, &pos, key, sizeof(key))) return 0;
    pos = SkipJsonWs(json, size, pos);
    if (pos >= size || json[pos] != ':') return 0;
    ++pos;
    pos = SkipJsonWs(json, size, pos);
    if (StrEq(key, "code") && pos < size && json[pos] == '"') {
      if (!ReadJsonStringAt(json, size, &pos, code_out, code_cap)) return 0;
    } else {
      if (!SkipJsonAny(json, size, &pos, 0)) return 0;
    }
    pos = SkipJsonWs(json, size, pos);
    if (pos < size && json[pos] == '}') break;
    if (pos >= size || json[pos] != ',') return 0;
    ++pos;
  }
  return ValidTokenChars(code_out, StrLen(code_out), code_cap - 1);
}

int ElcAssetsContainCatalogId(const char* json, size_t size, const char* catalog_item_id) {
  if (!json || !catalog_item_id || !IsLowerHexN(catalog_item_id, StrLen(catalog_item_id), 32)) return 0;
  size_t pos = SkipJsonWs(json, size, 0);
  if (pos >= size || json[pos] != '[') return 0;
  ++pos;
  pos = SkipJsonWs(json, size, pos);
  if (pos < size && json[pos] == ']') return 0;

  for (;;) {
    pos = SkipJsonWs(json, size, pos);
    if (pos >= size || json[pos] != '{') return 0;
    ++pos;
    pos = SkipJsonWs(json, size, pos);
    if (pos < size && json[pos] != '}') {
      for (;;) {
        char key[64] = {0};
        if (!ReadJsonStringAt(json, size, &pos, key, sizeof(key))) return 0;
        pos = SkipJsonWs(json, size, pos);
        if (pos >= size || json[pos] != ':') return 0;
        ++pos;
        pos = SkipJsonWs(json, size, pos);
        if (StrEq(key, "catalogItemId") && pos < size && json[pos] == '"') {
          char cid[64] = {0};
          if (!ReadJsonStringAt(json, size, &pos, cid, sizeof(cid))) return 0;
          if (StrLen(cid) == 32) {
            int match = 1;
            for (size_t i = 0; i < 32; ++i) {
              if (LowerChar(cid[i]) != catalog_item_id[i]) {
                match = 0;
                break;
              }
            }
            if (match) return 1;
          }
        } else {
          if (!SkipJsonAny(json, size, &pos, 0)) return 0;
        }
        pos = SkipJsonWs(json, size, pos);
        if (pos < size && json[pos] == '}') break;
        if (pos >= size || json[pos] != ',') return 0;
        ++pos;
      }
    }
    ++pos;
    pos = SkipJsonWs(json, size, pos);
    if (pos < size && json[pos] == ']') break;
    if (pos >= size || json[pos] != ',') return 0;
    ++pos;
  }
  return 0;
}

/* Appends `-epicusername=<value>` quoting and escaping `"` and trailing `\` for CommandLineToArgvW. */
static int AppendWindowsArgValue(char* dst, size_t cap, size_t* at, const char* prefix, const char* val) {
  int needs_quote = (val[0] == 0);
  for (size_t i = 0; val[i]; ++i) {
    if (val[i] == ' ' || val[i] == '\t' || val[i] == '"') needs_quote = 1;
  }
  if (!AppendStr(dst, cap, &at[0], prefix)) return 0;
  if (!needs_quote) return AppendStr(dst, cap, at, val);
  if (!AppendChar(dst, cap, at, '"')) return 0;
  size_t slashes = 0;
  for (size_t i = 0; val[i]; ++i) {
    if (val[i] == '\\') {
      ++slashes;
    } else if (val[i] == '"') {
      for (size_t s = 0; s < slashes * 2 + 1; ++s) {
        if (!AppendChar(dst, cap, at, '\\')) return 0;
      }
      if (!AppendChar(dst, cap, at, '"')) return 0;
      slashes = 0;
    } else {
      for (size_t s = 0; s < slashes; ++s) {
        if (!AppendChar(dst, cap, at, '\\')) return 0;
      }
      slashes = 0;
      if (!AppendChar(dst, cap, at, val[i])) return 0;
    }
  }
  for (size_t s = 0; s < slashes * 2; ++s) {
    if (!AppendChar(dst, cap, at, '\\')) return 0;
  }
  return AppendChar(dst, cap, at, '"');
}

size_t ElcFormatOfflineCommandLine(const ElcLaunchConfig* cfg, char* out, size_t cap) {
  if (!cfg || !out || !cfg->executable[0]) return 0;
  size_t at = 0;
  if (!AppendChar(out, cap, &at, '"') || !AppendStr(out, cap, &at, cfg->executable) ||
      !AppendChar(out, cap, &at, '"')) {
    return 0;
  }
  const size_t exe_end = at;
  if (cfg->arguments[0]) {
    if (!AppendChar(out, cap, &at, ' ') || !AppendStr(out, cap, &at, cfg->arguments)) return 0;
    if (at - exe_end - 1 > ELC_PS5_CHAIN_ARGS_MAX) return 0;
  }
  return at;
}

static size_t FormatOnline(const ElcLaunchConfig* cfg, const char* display_name, const char* account_id,
                           const char* exchange_code, const char* ovt_windows_path, char* out, size_t cap) {
  size_t at = 0;
  if (!AppendChar(out, cap, &at, '"') || !AppendStr(out, cap, &at, cfg->executable) ||
      !AppendChar(out, cap, &at, '"')) {
    return 0;
  }
  const size_t exe_end = at;
  if (cfg->arguments[0]) {
    if (!AppendChar(out, cap, &at, ' ') || !AppendStr(out, cap, &at, cfg->arguments)) return 0;
  }
  if (!AppendStr(out, cap, &at, " -AUTH_LOGIN=unused -AUTH_PASSWORD=") || !AppendStr(out, cap, &at, exchange_code) ||
      !AppendStr(out, cap, &at, " -AUTH_TYPE=exchangecode") ||
      !AppendWindowsArgValue(out, cap, &at, " -epicapp=", cfg->app_name) ||
      !AppendStr(out, cap, &at, " -epicenv=Prod")) {
    return 0;
  }
  if (ovt_windows_path && ovt_windows_path[0]) {
    if (!AppendWindowsArgValue(out, cap, &at, " -epicovt=", ovt_windows_path)) return 0;
  }
  if (!AppendStr(out, cap, &at, " -EpicPortal") ||
      !AppendWindowsArgValue(out, cap, &at, " -epicusername=", display_name) ||
      !AppendStr(out, cap, &at, " -epicuserid=") || !AppendStr(out, cap, &at, account_id) ||
      !AppendWindowsArgValue(out, cap, &at, " -epiclocale=", cfg->locale[0] ? cfg->locale : "en") ||
      !AppendWindowsArgValue(out, cap, &at, " -epicsandboxid=", cfg->namespace_id)) {
    return 0;
  }
  if (cfg->deployment_id[0]) {
    if (!AppendWindowsArgValue(out, cap, &at, " -epicdeploymentid=", cfg->deployment_id)) return 0;
  }
  if (at <= exe_end + 1 || (at - exe_end - 1) > ELC_PS5_CHAIN_ARGS_MAX) return 0;
  return at;
}

size_t ElcFormatOnlineCommandLine(const ElcLaunchConfig* cfg, const ElcSession* session, const char* exchange_code,
                                  const char* ovt_windows_path, char* out, size_t cap) {
  if (!cfg || !session || !exchange_code || !out || !cfg->executable[0] || !exchange_code[0]) return 0;
  /* The display name is only shown by the game: rather than refuse the start, shorten it until the line fits. */
  char name[ELC_MAX_NAME];
  size_t len = 0;
  while (session->display_name[len] && len + 1 < sizeof(name)) {
    name[len] = session->display_name[len];
    ++len;
  }
  name[len] = 0;
  for (;;) {
    const size_t at = FormatOnline(cfg, name, session->account_id, exchange_code, ovt_windows_path, out, cap);
    if (at) {
      ElcWipe(name, sizeof(name));
      return at;
    }
    if (len == 0) break;
    /* Drop one UTF-8 character: continuation bytes are 10xxxxxx. */
    do {
      --len;
    } while (len > 0 && ((unsigned char)name[len] & 0xC0u) == 0x80u);
    name[len] = 0;
  }
  ElcWipe(name, sizeof(name));
  ElcWipe(out, cap);
  return 0;
}
