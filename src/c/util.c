#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "tmt_internal.h"
#include "pal.h"
#include "tmt_gate_policy.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

void sb_init(tmt_strbuf *sb) {
  sb->data = NULL;
  sb->len = 0;
  sb->cap = 0;
}

void sb_free(tmt_strbuf *sb) {
  free(sb->data);
  sb->data = NULL;
  sb->len = 0;
  sb->cap = 0;
}

static int sb_reserve(tmt_strbuf *sb, size_t extra) {
  if (sb->len + extra + 1 <= sb->cap) return 0;
  size_t ncap = sb->cap ? sb->cap * 2 : 256;
  while (ncap < sb->len + extra + 1) ncap *= 2;
  char *p = (char *)realloc(sb->data, ncap);
  if (!p) return -1;
  sb->data = p;
  sb->cap = ncap;
  return 0;
}

int sb_append(tmt_strbuf *sb, const char *s, size_t n) {
  if (sb_reserve(sb, n) != 0) return -1;
  if (n > 0) memcpy(sb->data + sb->len, s, n);
  sb->len += n;
  sb->data[sb->len] = '\0';
  return 0;
}

int sb_append_str(tmt_strbuf *sb, const char *s) {
  return sb_append(sb, s ? s : "", s ? strlen(s) : 0);
}

int sb_appendf(tmt_strbuf *sb, const char *fmt, ...) {
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need < 0) { va_end(ap2); return -1; }
  if (sb_reserve(sb, (size_t)need) != 0) { va_end(ap2); return -1; }
  vsnprintf(sb->data + sb->len, (size_t)need + 1, fmt, ap2);
  va_end(ap2);
  sb->len += (size_t)need;
  return 0;
}

/* Length of the well-formed UTF-8 sequence at p (1-4), or 0 when it is not one (a cut sequence, an
   overlong form, a surrogate, beyond U+10FFFF) */
size_t tmt_utf8_seq_len(const unsigned char *p) {
  unsigned char c = p[0];
  if (c < 0x80) return 1;
  size_t n;
  uint32_t cp;
  if (c >= 0xC2 && c <= 0xDF) { n = 2; cp = c & 0x1F; }
  else if (c >= 0xE0 && c <= 0xEF) { n = 3; cp = c & 0x0F; }
  else if (c >= 0xF0 && c <= 0xF4) { n = 4; cp = c & 0x07; }
  else return 0;
  for (size_t k = 1; k < n; k++) {
    if ((p[k] & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (p[k] & 0x3F);
  }
  if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
  return n;
}

void sb_append_json_escaped(tmt_strbuf *sb, const char *s) {
  sb_append(sb, "\"", 1);
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      unsigned char c = *p;
      if (c >= 0x80) {
        /* JSON is UTF-8: a byte that is not part of a whole character (command output cut in the
           middle of one, another encoding) becomes U+FFFD */
        size_t n = tmt_utf8_seq_len(p);
        if (n == 0) {
          sb_append(sb, "\\ufffd", 6);
        } else {
          sb_append(sb, (const char *)p, n);
          p += n - 1;
        }
        continue;
      }
      if (c == '"') sb_append(sb, "\\\"", 2);
      else if (c == '\\') sb_append(sb, "\\\\", 2);
      else if (c == '\b') sb_append(sb, "\\b", 2);
      else if (c == '\f') sb_append(sb, "\\f", 2);
      else if (c == '\n') sb_append(sb, "\\n", 2);
      else if (c == '\r') sb_append(sb, "\\r", 2);
      else if (c == '\t') sb_append(sb, "\\t", 2);
      else if (c < 0x20) sb_appendf(sb, "\\u%04x", (unsigned)c);
      else sb_append(sb, (const char *)p, 1);
    }
  }
  sb_append(sb, "\"", 1);
}

char *tmt_read_file(const char *path, size_t *out_len) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return NULL;
  if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
  long sz = ftell(fp);
  if (sz < 0) { fclose(fp); return NULL; }
  rewind(fp);
  char *buf = (char *)malloc((size_t)sz + 1);
  if (!buf) { fclose(fp); return NULL; }
  size_t rd = sz > 0 ? fread(buf, 1, (size_t)sz, fp) : 0;
  fclose(fp);
  if (rd != (size_t)sz) { free(buf); return NULL; }
  buf[sz] = '\0';
  if (out_len) *out_len = (size_t)sz;
  return buf;
}

static int open_regular_input(const char *path) {
  struct stat st;
  if (!path || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
  /* Recheck the opened file in case the path changed after stat. */
  int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
    close(fd);
    return -1;
  }
  return fd;
}

bool tmt_file_is_archive(const char *path) {
  int fd = open_regular_input(path);
  if (fd < 0) return false;
  unsigned char h[8];
  ssize_t n = read(fd, h, sizeof(h));
  close(fd);
  return n == 8 && (!memcmp(h, "!<arch>\n", 8) || !memcmp(h, "!<thin>\n", 8));
}

static uint32_t object_u32(const uint8_t *b, bool little) {
  if (little) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8u) | ((uint32_t)b[2] << 16u) | ((uint32_t)b[3] << 24u);
  }
  return (uint32_t)b[3] | ((uint32_t)b[2] << 8u) | ((uint32_t)b[1] << 16u) | ((uint32_t)b[0] << 24u);
}

bool tmt_file_is_object(const char *path) {
  int fd = open_regular_input(path);
  if (fd < 0) return false;
  uint8_t h[64];
  ssize_t n = read(fd, h, sizeof(h));
  uint32_t magic = n >= 4 ? object_u32(h, false) : 0;
  bool fat64 = magic == 0xcafebabfu || magic == 0xbfbafecau;
  bool fat = fat64 || magic == 0xcafebabeu || magic == 0xbebafecau;
  if (fat) {
    /* The first fat_arch (or fat_arch_64) starts at 8, its offset field at 16.
       Java class files share the magic. Require a real Mach-O slice. */
    bool le = magic == 0xbebafecau || magic == 0xbfbafecau;
    uint32_t count = n >= 8 ? object_u32(h + 4, le) : 0;
    if (!count || count > 64 || n < (fat64 ? 24 : 20)) {
      close(fd);
      return false;
    }
    uint64_t offset = object_u32(h + 16, le);
    if (fat64) {
      uint64_t next = object_u32(h + 20, le);
      offset = le ? (next << 32) | offset : (offset << 32) | next;
    }
    struct stat st;
    if (offset < 8 + count * (fat64 ? 32u : 20u) || fstat(fd, &st) != 0 ||
        st.st_size < 16 || offset > (uint64_t)(st.st_size - 16)) {
      close(fd);
      return false;
    }
    n = pread(fd, h, 16, (off_t)offset);
    magic = n == 16 ? object_u32(h, false) : 0;
  }
  close(fd);
  bool mach_le = magic == 0xcefaedfeu || magic == 0xcffaedfeu;
  if (mach_le || magic == 0xfeedfaceu || magic == 0xfeedfacfu) {
    return n >= 16 && object_u32(h + 12, mach_le) == 1; /* MH_OBJECT */
  }
  if (fat || n <= 0) return false;
  if (magic == 0x7f454c46u) { /* ELF ET_REL */
    return n >= 18 && ((h[5] == 1 && h[16] == 1 && h[17] == 0) ||
                       (h[5] == 2 && h[16] == 0 && h[17] == 1));
  }
  if (magic == 0x4243c0deu || magic == 0xdec0170bu) return true; /* LLVM bitcode */
  /* COFF has no single magic. Keep text files out of the suffix fallback. */
  const char *ext = strrchr(path, '.');
  if (!ext || strcasecmp(ext, ".obj") != 0) return false;
  for (ssize_t i = 0; i < n; i++) {
    if (h[i] == 0x7f || (h[i] < 0x20 && !isspace(h[i]))) return true;
  }
  return false;
}

int tmt_mkdir_p(const char *path) {
  char tmp[1024];
  size_t len = strlen(path);
  if (len == 0 || len >= sizeof(tmp)) return -1;
  memcpy(tmp, path, len + 1);
  for (size_t i = 1; i < len; i++) {
    if (tmp[i] == '/') {
      tmp[i] = '\0';
      if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
      tmp[i] = '/';
    }
  }
  if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
  return 0;
}

int tmt_write_file_atomic(const char *path, const void *data, size_t len) {
  char tmp[1280];
  int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%u", path, (long)getpid(), (unsigned)rand());
  if (n <= 0 || (size_t)n >= sizeof(tmp)) return -1;
  int fd = open(tmp, O_CREAT | O_EXCL | O_WRONLY, 0644);
  if (fd < 0) return -1;
  const uint8_t *p = (const uint8_t *)data;
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, p + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      close(fd);
      unlink(tmp);
      return -1;
    }
    off += (size_t)w;
  }
  if (close(fd) != 0) { unlink(tmp); return -1; }
  if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
  return 0;
}

int tmt_copy_into(int in, int out) {
  struct stat st;
  if (fstat(in, &st) != 0 || lseek(in, 0, SEEK_SET) != 0) return -1;
  char buf[65536];
  ssize_t got = 0;
  bool ok = true;
  while (ok && (got = read(in, buf, sizeof(buf))) != 0) {
    if (got < 0) {
      ok = errno == EINTR;
      continue;
    }
    for (ssize_t off = 0, w; ok && off < got; off += w > 0 ? w : 0) {
      w = write(out, buf + off, (size_t)(got - off));
      ok = w >= 0 || errno == EINTR;
    }
  }
#ifdef __APPLE__
  struct timespec times[2] = { st.st_atimespec, st.st_mtimespec };
#else
  struct timespec times[2] = { st.st_atim, st.st_mtim };
#endif
  return ok && fchmod(out, st.st_mode & 07777) == 0 && futimens(out, times) == 0 ? 0 : -1;
}

int tmt_copy_open_file(int in, int dirfd, const char *dst) {
  int out = openat(dirfd, dst, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (out < 0) return -1;
  bool ok = tmt_copy_into(in, out) == 0;
  int why = errno;
  if (close(out) != 0 && ok) {
    ok = false;
    why = errno;
  }
  if (!ok) (void)unlinkat(dirfd, dst, 0);
  errno = why;
  return ok ? 0 : -1;
}

int tmt_copy_file(int srcfd, const char *src, int dirfd, const char *dst) {
  int in = openat(srcfd, src, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (in < 0) return -1;
  struct stat st;
  int done = -1;
  if (fstat(in, &st) == 0) {
    if (S_ISREG(st.st_mode)) done = tmt_copy_open_file(in, dirfd, dst);
    else errno = EINVAL;
  }
  int why = errno;
  close(in);
  errno = why;
  return done;
}

#ifdef __APPLE__
void tmt_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)UINT32_MAX) chunk = (size_t)UINT32_MAX;
    CC_SHA256_Update(&ctx, data + off, (CC_LONG)chunk);
    off += chunk;
  }
  CC_SHA256_Final(out, &ctx);
}
#else
/* Self-contained SHA-256 (FIPS 180-4) */
static const uint32_t sha256_k[64] = {
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
  0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
  0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
  0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
  0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
  0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
  0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void sha256_transform(uint32_t st[8], const uint8_t blk[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++) {
    w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
           ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
  }
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = h + S1 + ch + sha256_k[i] + w[i];
    uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  st[0] += a; st[1] += b; st[2] += c; st[3] += d;
  st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

void tmt_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
  uint32_t st[8] = {
    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
    0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
  };
  size_t off = 0;
  while (off + 64 <= len) {
    sha256_transform(st, data + off);
    off += 64;
  }
  uint8_t pad[128];
  memset(pad, 0, sizeof(pad));
  size_t rem = len - off;
  if (rem > 0) memcpy(pad, data + off, rem);
  pad[rem] = 0x80;
  size_t pad_len = (rem < 56) ? 64 : 128;
  uint64_t bit_len = (uint64_t)len * 8ULL;
  for (int i = 0; i < 8; i++) {
    pad[pad_len - 1 - i] = (uint8_t)(bit_len >> (i * 8));
  }
  sha256_transform(st, pad);
  if (pad_len == 128) sha256_transform(st, pad + 64);
  for (int i = 0; i < 8; i++) {
    out[i * 4] = (uint8_t)(st[i] >> 24);
    out[i * 4 + 1] = (uint8_t)(st[i] >> 16);
    out[i * 4 + 2] = (uint8_t)(st[i] >> 8);
    out[i * 4 + 3] = (uint8_t)st[i];
  }
}
#endif

void tmt_sha256_hex(const uint8_t *data, size_t len, char out[65]) {
  static const char hex[] = "0123456789abcdef";
  uint8_t d[32];
  tmt_sha256(data, len, d);
  for (int i = 0; i < 32; i++) {
    out[i * 2] = hex[d[i] >> 4];
    out[i * 2 + 1] = hex[d[i] & 0x0f];
  }
  out[64] = '\0';
}

int tmt_sha256_file_hex(const char *path, char out[65], bool (*cancel)(uint32_t *)) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  int rc = tmt_sha256_fd_hex(fd, out, cancel);
  return close(fd) ? -1 : rc;
}

int tmt_sha256_fd_hex(int fd, char out[65], bool (*cancel)(uint32_t *)) {
  static const char hex[] = "0123456789abcdef";
  uint8_t buf[65536];
  uint8_t digest[32];
#ifdef __APPLE__
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  for (;;) {
    if (cancel && cancel(NULL)) return -1;
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n > 0) {
      CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
    } else if (n == 0) {
      break;
    } else if (errno == EINTR) {
      continue;
    } else {
      return -1;
    }
  }
  CC_SHA256_Final(digest, &ctx);
#else
  uint32_t st[8] = {
    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
    0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
  };
  uint8_t tail[64];
  size_t tail_len = 0;
  uint64_t total = 0;
  for (;;) {
    if (cancel && cancel(NULL)) return -1;
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n > 0) {
      size_t off = 0, un = (size_t)n;
      total += (uint64_t)un;
      if (tail_len > 0) {
        size_t need = 64 - tail_len;
        size_t take = un < need ? un : need;
        memcpy(tail + tail_len, buf, take);
        tail_len += take;
        off += take;
        if (tail_len == 64) {
          sha256_transform(st, tail);
          tail_len = 0;
        }
      }
      while (off + 64 <= un) {
        sha256_transform(st, buf + off);
        off += 64;
      }
      if (off < un) {
        tail_len = un - off;
        memcpy(tail, buf + off, tail_len);
      }
    } else if (n == 0) {
      break;
    } else if (errno == EINTR) {
      continue;
    } else {
      return -1;
    }
  }
  uint8_t pad[128];
  memset(pad, 0, sizeof(pad));
  if (tail_len > 0) memcpy(pad, tail, tail_len);
  pad[tail_len] = 0x80;
  size_t pad_len = (tail_len < 56) ? 64 : 128;
  uint64_t bit_len = total * 8ULL;
  for (int i = 0; i < 8; i++) {
    pad[pad_len - 1 - i] = (uint8_t)(bit_len >> (i * 8));
  }
  sha256_transform(st, pad);
  if (pad_len == 128) sha256_transform(st, pad + 64);
  for (int i = 0; i < 8; i++) {
    digest[i * 4] = (uint8_t)(st[i] >> 24);
    digest[i * 4 + 1] = (uint8_t)(st[i] >> 16);
    digest[i * 4 + 2] = (uint8_t)(st[i] >> 8);
    digest[i * 4 + 3] = (uint8_t)st[i];
  }
#endif
  for (int i = 0; i < 32; i++) {
    out[i * 2] = hex[digest[i] >> 4];
    out[i * 2 + 1] = hex[digest[i] & 0x0f];
  }
  out[64] = '\0';
  return 0;
}

uint64_t tmt_fnv1a64(const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

/* Strip ANSI CSI/OSC escapes, C0/C1 controls, BiDi overrides, and embedded newlines */
void tmt_sanitize_terminal(const char *in, char *out, size_t out_cap) {
  if (out_cap == 0) return;
  if (!in) { out[0] = '\0'; return; }
  size_t j = 0;
  const unsigned char *p = (const unsigned char *)in;
  while (*p && j + 1 < out_cap) {
    if (*p == 0x1b) {
      p++;
      if (*p == '[') {
        p++;
        while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++;
        if (*p) p++;
      } else if (*p == ']') {
        p++;
        while (*p && *p != 0x07 && !(*p == 0x1b && p[1] == '\\')) p++;
        if (*p == 0x07) p++;
        else if (*p == 0x1b) p += 2;
      }
      continue;
    }
    /* UTF-8 BiDi overrides U+202A..U+202E (E2 80 AA..AE) and U+2066..U+2069 (E2 81 A6..A9) */
    if (p[0] == 0xe2 && p[1] == 0x80 && (p[2] >= 0xaa && p[2] <= 0xae)) { p += 3; continue; }
    if (p[0] == 0xe2 && p[1] == 0x81 && (p[2] >= 0xa6 && p[2] <= 0xa9)) { p += 3; continue; }
    if (*p == '\n' || *p == '\r' || *p == '\t') {
      out[j++] = ' ';
      p++;
      continue;
    }
    if (*p < 0x20 || *p == 0x7f) { p++; continue; }
    if (p[0] == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) { p += 2; continue; } /* C1 */
    if (*p >= 0x80) {
      /* Whole characters only: a byte of a cut or foreign sequence becomes '?', and a character
         that does not fit is not cut either */
      size_t n = tmt_utf8_seq_len(p);
      if (n == 0) {
        /* A character cut by an earlier limit at the very end (fewer than 4 bytes, none ASCII) is
           dropped */
        size_t k = 0;
        while (k < 4 && p[k] >= 0x80) k++;
        if (k < 4 && p[k] == '\0') break;
        out[j++] = '?';
        p++;
        continue;
      }
      if (j + n >= out_cap) break;
      memcpy(out + j, p, n);
      j += n;
      p += n;
      continue;
    }
    out[j++] = (char)*p++;
  }
  out[j] = '\0';
}

/* Options whose value is a path. All take it as the next argument ("-I dir"); the first
   K_JOINED_PATH_OPTIONS are also rewritten in their joined form ("-Idir"). The joined forms of
   -include / -imacros are left alone: they are prefixes of other options (-include-pch). */
static const char *const k_path_options[] = { "-I", "-iquote", "-isystem", "-idirafter", "-include", "-imacros" };
#define K_JOINED_PATH_OPTIONS 4

static const char *path_option_named(const char *arg) {
  for (size_t i = 0; i < sizeof(k_path_options) / sizeof(k_path_options[0]); i++) {
    if (strcmp(arg, k_path_options[i]) == 0) return k_path_options[i];
  }
  return NULL;
}

static const char *path_option_prefix(const char *arg) {
  for (size_t i = 0; i < K_JOINED_PATH_OPTIONS; i++) {
    size_t len = strlen(k_path_options[i]);
    if (strncmp(arg, k_path_options[i], len) == 0 && arg[len] != '\0') return k_path_options[i];
  }
  return NULL;
}

/* "/abs" is already absolute, "=dir" is relative to the sysroot, "-..." is another option */
static bool is_project_relative(const char *value) {
  return value[0] != '/' && value[0] != '=' && value[0] != '-';
}

/* libclang resolves relative paths against the process's directory, which differs between a
   direct scan (wherever tmtc was started) and tmt-cc inside the build (wherever make runs it).
   Relative include paths are therefore pinned to the project root before they are used. */
void tmt_resolve_parse_arg(const char *abs_proj, const char *prev_arg, const char *arg,
                           char *out, size_t out_cap) {
  if (prev_arg && path_option_named(prev_arg) && !path_option_named(arg)) {
    if (is_project_relative(arg)) snprintf(out, out_cap, "%s/%s", abs_proj, arg);
    else snprintf(out, out_cap, "%s", arg);
    return;
  }
  const char *prefix = path_option_prefix(arg);
  if (prefix && is_project_relative(arg + strlen(prefix))) {
    snprintf(out, out_cap, "%s%s/%s", prefix, abs_proj, arg + strlen(prefix));
    return;
  }
  snprintf(out, out_cap, "%s", arg);
}

int tmt_clone_include_normalize(const char *in, char *out, size_t out_cap, int *out_up_depth,
                                char *err, size_t err_cap) {
  const char *why = !*in ? "must not be empty" : *in == '/' ? "must be relative" : NULL;
  size_t used = 0;
  int depth = 0;
  bool body = false;
  for (const char *p = in; !why && *p;) {
    if (*p == '/') { p++; continue; }
    size_t n = strcspn(p, "/");
    const char *part = p;
    p += n;
    if (n == 1 && part[0] == '.') continue;
    bool parent = n == 2 && memcmp(part, "..", 2) == 0;
    if (!tmt_clone_include_segment_ok(parent, body)) {
      why = "allows '..' only in leading segments";
      break;
    }
    for (size_t i = 0; i < n; i++) {
      if ((unsigned char)part[i] < 32 || part[i] == 127) why = "contains a control character";
    }
    if (why) break;
    if (used >= out_cap || n >= out_cap - used - (used != 0) || (parent && depth == INT_MAX)) {
      why = "is too long";
      break;
    }
    if (parent) depth++;
    else body = true;
    if (used) out[used++] = '/';
    memcpy(out + used, part, n);
    used += n;
  }
  if (!why && !depth) why = "must point outside the project root, starting with ../";
  if (!why && !body) why = "must name a specific path, not an ancestor directory alone";
  if (why) {
    snprintf(err, err_cap, "clone_include %s", why);
    return -1;
  }
  out[used] = 0;
  if (out_up_depth) *out_up_depth = depth;
  return 0;
}

int tmt_clone_exclude_normalize(const char *in, char *out, size_t out_cap, char *err, size_t err_cap) {
  if (!in[0]) {
    snprintf(err, err_cap, "clone exclusion must not be empty");
    return -1;
  }
  for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
    if (*p < 0x20 || *p == 0x7f) {
      snprintf(err, err_cap, "clone exclusion contains a control character");
      return -1;
    }
  }
  if (in[0] == '/') {
    snprintf(err, err_cap, "clone exclusion '%s' must be relative to the project root", in);
    return -1;
  }
  size_t used = 0;
  const char *p = in;
  while (*p) {
    const char *slash = strchr(p, '/');
    size_t n = slash ? (size_t)(slash - p) : strlen(p);
    if (n == 2 && p[0] == '.' && p[1] == '.') {
      snprintf(err, err_cap, "clone exclusion '%s' must stay inside the project ('..')", in);
      return -1;
    }
    if (n > 0 && !(n == 1 && p[0] == '.')) {
      size_t need = n + (used > 0 ? 1 : 0);
      if (used + need >= out_cap) {
        snprintf(err, err_cap, "clone exclusion exceeds maximum length (%zu bytes)", out_cap - 1);
        return -1;
      }
      if (used > 0) out[used++] = '/';
      memcpy(out + used, p, n);
      used += n;
    }
    p += n;
    if (*p == '/') p++;
  }
  if (used == 0) {
    snprintf(err, err_cap, "clone exclusion '%s' would exclude the whole project", in);
    return -1;
  }
  out[used] = '\0';
  return 0;
}

int tmt_clone_exclude_relation(const char *rel, const char (*excludes)[TMT_CLONE_EXCLUDE_LEN], int count,
                               bool fold_case) {
  int (*cmp)(const char *, const char *, size_t) = fold_case ? strncasecmp : strncmp;
  int relation = TMT_CLONE_KEEP;
  size_t rl = strlen(rel);
  for (int i = 0; i < count; i++) {
    const char *ex = excludes[i];
    size_t el = strlen(ex);
    /* A match also bounds the index that follows: neither string ends before it */
    if (cmp(rel, ex, el) == 0 && (rel[el] == '\0' || rel[el] == '/')) return TMT_CLONE_SKIP;
    if (cmp(ex, rel, rl) == 0 && ex[rl] == '/') relation = TMT_CLONE_DESCEND;
  }
  return relation;
}

/* Length of s[0..n) without trailing blanks */
static size_t trim_blank_end(const char *s, size_t n) {
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) n--;
  return n;
}

/* The reason after a directive, without blanks around it or the end of a block comment */
static void ignore_reason_copy(const char *text, char out[128]) {
  while (*text == ' ' || *text == '\t') text++;
  snprintf(out, 128, "%s", text);
  size_t n = trim_blank_end(out, strlen(out));
  if (n >= 2 && memcmp(out + n - 2, "*/", 2) == 0) n = trim_blank_end(out, n - 2);
  out[n] = '\0';
}

/* [s, e) is a decimal column (at most 9 digits) equal to col */
static bool span_is_column(const char *s, const char *e, uint32_t col) {
  if (s == e || e - s > 9) return false;
  uint32_t v = 0;
  for (; s < e; s++) {
    if (*s < '0' || *s > '9') return false;
    v = v * 10u + (uint32_t)(*s - '0');
  }
  return v == col;
}

static bool span_is(const char *s, const char *e, const char *word) {
  size_t n = strlen(word);
  return (size_t)(e - s) == n && memcmp(s, word, n) == 0;
}

/* Read escapes only in selector text. The original spelling stays in SITE2. */
static bool selector_escape(const char *p, size_t left) {
  return left >= 2 && p[0] == '\\' && (p[1] == ',' || p[1] == ']' || p[1] == '\\');
}

static const char *selector_delimiter(const char *p, const char *end, char delimiter) {
  while (p < end && *p != delimiter) {
    p += selector_escape(p, (size_t)(end - p)) ? 2 : 1;
  }
  return p;
}

/* Compare a selector with the unescaped replacement, ignoring blanks in both. */
static bool equal_ignoring_blanks(const char *s, size_t n, const char *word) {
  size_t i = 0;
  for (;;) {
    while (i < n && isspace((unsigned char)s[i])) i++;
    while (isspace((unsigned char)*word)) word++;
    if (i == n || !*word) return i == n && !*word;
    if (selector_escape(s + i, n - i)) i++;
    if (s[i] != *word) return false;
    i++;
    word++;
  }
}

#define IGNORE_ITEM_SEP '\x1f'
#define IGNORE_REASON_SEP '\x1e'

/* Copy text into p with control characters (the separators among them) turned into blanks */
static char *copy_printable(char *p, const char *text, size_t n) {
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)text[i];
    *p++ = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
  }
  return p;
}

/* Append the item "<entries>\x1e<reason>" to spec, or nothing when it does not fit */
static bool spec_append_item(char *spec, size_t cap, const char *entries, const char *entries_end,
                             const char *reason) {
  size_t used = strlen(spec);
  size_t elen = (size_t)(entries_end - entries);
  size_t need = (used ? 1 : 0) + elen + 1 + strlen(reason);
  if (used + need >= cap) return false;
  char *p = spec + used;
  if (used) *p++ = IGNORE_ITEM_SEP;
  p = copy_printable(p, entries, elen);
  *p++ = IGNORE_REASON_SEP;
  p = copy_printable(p, reason, strlen(reason));
  *p = '\0';
  return true;
}

bool tmt_ignore_spec_append(char *spec, size_t cap, const char *after_tag) {
  const char *entries = "*", *entries_end = entries + 1, *reason_src = after_tag;
  /* Blanks before the bracket: read as the reason, "[rule]" would ignore every rule */
  const char *open = after_tag + strspn(after_tag, " \t");
  if (*open == '[') {
    const char *close = selector_delimiter(open + 1, open + strlen(open), ']');
    if (!*close) return false;
    entries = open + 1;
    entries_end = close;
    reason_src = close + 1;
  }
  char reason[128];
  ignore_reason_copy(reason_src, reason);
  return spec_append_item(spec, cap, entries, entries_end, reason);
}

bool tmt_ignore_spec_append_all(char *spec, size_t cap, const char *reason) {
  static const char star[] = "*";
  char copy[128];
  snprintf(copy, sizeof(copy), "%s", reason);
  return spec_append_item(spec, cap, star, star + 1, copy);
}

/* One entry [p, e): a name, then optionally "@col", then optionally ":replacement". With
   replacement NULL only entries without a replacement count, and with rule 0 only "*" (covers_all). */
static bool ignore_entry_matches(const char *p, const char *e, uint32_t rule, uint32_t col,
                                 const char *replacement) {
  const char *colon = memchr(p, ':', (size_t)(e - p));
  const char *head_end = colon ? colon : e;
  const char *at = memchr(p, '@', (size_t)(head_end - p));
  const char *name_end = at ? at : head_end;
  if (at && !span_is_column(at + 1, head_end, col)) return false;
  if (colon && (!replacement || !equal_ignoring_blanks(colon + 1, (size_t)(e - colon - 1), replacement))) {
    return false;
  }
  if (span_is(p, name_end, "*")) return true;
  /* tmt_rule_name answers "unknown" for a number that is no rule */
  return rule >= 1 && rule <= TMT_RULE_LAST && span_is(p, name_end, tmt_rule_name(rule));
}

static bool ignore_spec_find(const char *spec, uint32_t rule, uint32_t col, const char *replacement,
                             char reason_out[128]) {
  reason_out[0] = '\0';
  for (const char *item = spec; *item;) {
    const char *item_end = strchr(item, IGNORE_ITEM_SEP);
    if (!item_end) item_end = item + strlen(item);
    const char *rsep = memchr(item, IGNORE_REASON_SEP, (size_t)(item_end - item));
    if (!rsep) rsep = item_end;
    /* Comma-separated entries; blanks around them are ignored */
    for (const char *p = item; p < rsep;) {
      const char *end = selector_delimiter(p, rsep, ',');
      while (*p == ' ') p++; /* stops at the ',' or separator at end at the latest */
      const char *e = p + trim_blank_end(p, (size_t)(end - p));
      if (ignore_entry_matches(p, e, rule, col, replacement)) {
        size_t rl = rsep < item_end ? (size_t)(item_end - rsep - 1) : 0;
        if (rl > 127) rl = 127; /* a SITE2 record may carry a longer one */
        memcpy(reason_out, rsep + 1, rl);
        reason_out[rl] = '\0';
        return true;
      }
      p = end + 1;
    }
    if (!*item_end) break;
    item = item_end + 1;
  }
  return false;
}

bool tmt_ignore_spec_match(const char *spec, uint32_t rule, uint32_t col, const char *replacement,
                           char reason_out[128]) {
  return ignore_spec_find(spec, rule, col, replacement ? replacement : "", reason_out);
}

bool tmt_ignore_spec_covers_all(const char *spec, uint32_t col, char reason_out[128]) {
  return ignore_spec_find(spec, 0, col, NULL, reason_out);
}

/* An identifier id[0..n) named like an index or a length, compared case-insensitively */
static bool name_is_bound(const char *id, size_t n) {
  static const char *const exact[] = { "i", "j", "k", "n", "sizeof", NULL };
  static const char *const prefixes[] = { "n_", "num_", NULL }; /* n_items, num_rows */
  static const char *const tails[] = { "idx", "index", "pos", "off", "offset", "len", "length", "size",
                                       "count", "cnt", "cap", "capacity", "limit", "end", "nbytes", NULL };
  for (int e = 0; exact[e]; e++) {
    if (strlen(exact[e]) == n && strncasecmp(id, exact[e], n) == 0) return true;
  }
  for (int f = 0; prefixes[f]; f++) {
    size_t pl = strlen(prefixes[f]);
    if (n > pl && strncasecmp(id, prefixes[f], pl) == 0) return true;
  }
  for (int t = 0; tails[t]; t++) {
    size_t tl = strlen(tails[t]);
    if (n >= tl && strncasecmp(id + n - tl, tails[t], tl) == 0) return true;
  }
  return false;
}

bool tmt_expr_mentions_bound(const char *expr) {
  bool after_digit = false; /* a name right after a digit is a literal suffix (10u, 0x1f) */
  for (const char *p = expr; *p;) {
    if (isalpha((unsigned char)*p) || *p == '_') {
      const char *start = p;
      while (isalnum((unsigned char)*p) || *p == '_') p++;
      if (!after_digit && name_is_bound(start, (size_t)(p - start))) return true;
    } else {
      p++;
    }
    after_digit = isdigit((unsigned char)p[-1]) != 0;
  }
  return false;
}

bool tmt_expr_mentions_limit(const char *expr) {
  for (const char *p = expr; *p;) {
    /* Comments and string or character literals say nothing of the code */
    if (p[0] == '/' && p[1] == '*') {
      const char *close = strstr(p + 2, "*/");
      p = close ? close + 2 : p + strlen(p);
      continue;
    }
    if (p[0] == '/' && p[1] == '/') {
      while (*p && *p != '\n') p++;
      continue;
    }
    if (*p == '"' || *p == '\'') {
      char q = *p++;
      while (*p && *p != q) p += p[0] == '\\' && p[1] ? 2 : 1;
      if (*p) p++;
      continue;
    }
    if (isalpha((unsigned char)*p) || *p == '_') {
      /* An all-uppercase name holding MAX (SIZE_MAX, UINT32_MAX, ARENA_MAX_BYTES) */
      const char *start = p;
      bool upper = true;
      while (isalnum((unsigned char)*p) || *p == '_') {
        if (islower((unsigned char)*p)) upper = false;
        p++;
      }
      size_t nlen = (size_t)(p - start);
      for (size_t k = 0; upper && k + 3 <= nlen; k++) {
        if (memcmp(start + k, "MAX", 3) == 0) return true;
      }
    } else if (isdigit((unsigned char)*p)) {
      /* An integer literal of 2^31 or more (a floating literal is not one), in its base */
      unsigned base = 10;
      if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
      } else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
        base = 2;
        p += 2;
      } else if (p[0] == '0') {
        base = 8;
      }
      const char *digits = p;
      /* (a ' between digits is a C23 separator: 0xffff'ffffu) */
      while ((base == 16 ? isxdigit((unsigned char)*p) : isdigit((unsigned char)*p)) ||
             (*p == '\'' && p > digits && (base == 16 ? isxdigit((unsigned char)p[1]) : isdigit((unsigned char)p[1])))) p++;
      const char *end_digits = p;
      bool floating = *p == '.' || (base != 16 && (*p == 'e' || *p == 'E')) || (base == 16 && (*p == 'p' || *p == 'P'));
      while (isalnum((unsigned char)*p) || *p == '.') p++; /* suffixes (u, ULL), the rest of a float */
      if (floating || end_digits == digits) continue;
      /* Read until the value reaches 2^31: it cannot overflow before that */
      unsigned long long v = 0;
      for (const char *q = digits; q < end_digits; q++) {
        if (*q == '\'') continue;
        unsigned d = isdigit((unsigned char)*q) ? (unsigned)(*q - '0') : (unsigned)(tolower((unsigned char)*q) - 'a' + 10);
        if (d >= base) break; /* not a literal of this base (09, 0b2): judged no further */
        v = v * base + d;
        if (v >= 0x80000000ULL) return true;
      }
    } else if (*p == '.' && isdigit((unsigned char)p[1])) {
      /* A floating literal that starts with its point (.2147483648) */
      p++;
      while (isalnum((unsigned char)*p) || *p == '.') p++;
    } else {
      p++;
    }
  }
  return false;
}

/* ---- tmt:ignore directives of a whole file ---- */

static uint32_t map_line_of(const tmt_ignore_map *map, size_t off) {
  /* last line whose start is <= off (1-based) */
  size_t lo = 0, hi = map->nlines;
  while (hi - lo > 1) {
    size_t mid = lo + (hi - lo) / 2;
    if (map->line_start[mid] <= off) lo = mid;
    else hi = mid;
  }
  return (uint32_t)lo + 1;
}

/* The first tmt:ignore of a comment becomes a directive on the physical lines first..last the
   comment spans. text[0, len) is the comment's text with line splices removed. */
static int map_add_comment(tmt_ignore_map *map, const char *text, size_t len, uint32_t first, uint32_t last) {
  static const char tag[] = "tmt:ignore";
  const size_t tag_len = sizeof(tag) - 1;
  size_t at = 0;
  while (at + tag_len <= len && memcmp(text + at, tag, tag_len) != 0) at++;
  if (at + tag_len > len) return 0;
  char buf[1024];
  size_t rest = len - (at + tag_len);
  if (rest >= sizeof(buf)) rest = sizeof(buf) - 1;
  memcpy(buf, text + at + tag_len, rest);
  buf[rest] = '\0';
  char item[TMT_IGNORE_SPEC_LEN] = "";
  if (!tmt_ignore_spec_append(item, sizeof(item), buf)) return 0; /* malformed: ignores nothing */
  tmt_ignore_directive *grown =
      (tmt_ignore_directive *)realloc(map->dirs, (map->ndir + 1) * sizeof(*map->dirs));
  if (!grown) return -1;
  map->dirs = grown;
  tmt_ignore_directive *d = &map->dirs[map->ndir];
  d->item = strdup(item);
  if (!d->item) return -1;
  d->first_line = first;
  d->last_line = last;
  map->ndir++;
  return 0;
}

static bool is_ident_char(char c) {
  /* bytes of UTF-8 sequences: identifiers and preprocessing numbers may hold them (C23) */
  return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80;
}

/* A backslash, optional blanks (a clang extension) and a newline: a line splice, removed before
   anything else is read. Returns its length at src[i], or 0. */
static size_t splice_len(const char *src, size_t len, size_t i) {
  if (src[i] != '\\') return 0;
  size_t j = i + 1;
  while (j < len && (src[j] == ' ' || src[j] == '\t' || src[j] == '\r' || src[j] == '\f' || src[j] == '\v')) j++;
  return j < len && src[j] == '\n' ? j + 1 - i : 0;
}

int tmt_ignore_map_build(const char *src, size_t len, tmt_ignore_map *map) {
  memset(map, 0, sizeof(*map));
  size_t nlines = 1;
  for (size_t i = 0; i < len; i++) nlines += src[i] == '\n';
  map->line_start = (size_t *)calloc(nlines, sizeof(size_t));
  map->code = (uint8_t *)calloc(nlines, 1);
  /* The text with line splices removed, and the physical line of each of its characters */
  char *lg = (char *)malloc(len + 1);
  uint32_t *ln = (uint32_t *)malloc((len + 1) * sizeof(uint32_t));
  if (!map->line_start || !map->code || !lg || !ln) {
    free(lg);
    free(ln);
    tmt_ignore_map_free(map);
    return -1;
  }
  map->nlines = nlines;
  size_t n = 0;
  uint32_t line = 1;
  for (size_t i = 0; i < len;) {
    size_t sp = splice_len(src, len, i);
    if (sp) {
      i += sp;
      map->line_start[line++] = i;
      continue;
    }
    lg[n] = src[i];
    ln[n++] = line;
    if (src[i] == '\n') map->line_start[line++] = i + 1;
    i++;
  }

  int rc = 0;
  size_t i = 0;
  while (i < n && rc == 0) {
    char c = lg[i];
    if (c == '/' && i + 1 < n && lg[i + 1] == '/') {
      size_t e = i + 2;
      while (e < n && lg[e] != '\n') e++;
      /* it ends with the newline (on its last line), or with the file */
      rc = map_add_comment(map, lg + i + 2, e - (i + 2), ln[i], ln[e < n ? e : n - 1]);
      i = e;
      continue;
    }
    if (c == '/' && i + 1 < n && lg[i + 1] == '*') {
      size_t e = i + 2;
      while (e + 1 < n && !(lg[e] == '*' && lg[e + 1] == '/')) e++;
      bool closed = e + 1 < n;
      rc = map_add_comment(map, lg + i + 2, (closed ? e : n) - (i + 2), ln[i], ln[closed ? e + 1 : n - 1]);
      i = closed ? e + 2 : n;
      continue;
    }
    if (c == '"' || c == '\'') { /* a literal, up to its closing quote or the end of its line */
      size_t e = i + 1;
      while (e < n && lg[e] != c && lg[e] != '\n') e += (lg[e] == '\\' && e + 1 < n) ? 2 : 1;
      size_t stop = e < n && lg[e] == c ? e + 1 : e;
      for (size_t k = i; k < stop; k++) map->code[ln[k] - 1] = 1;
      i = stop;
      continue;
    }
    bool number = isdigit((unsigned char)c) || (c == '.' && i + 1 < n && isdigit((unsigned char)lg[i + 1]));
    if (number || is_ident_char(c)) {
      /* An identifier, or a preprocessing number: digits, letters, '.', an exponent sign after
         e, E, p or P, and ' before a digit or letter (C23 and C++14 digit separators). An
         identifier followed by ' is the prefix of a character literal (u8'a'). */
      size_t e = i + 1;
      while (e < n) {
        char d = lg[e];
        if (is_ident_char(d) || (number && d == '.')) e++;
        else if (number && (d == '+' || d == '-') && strchr("eEpP", lg[e - 1])) e++;
        else if (number && d == '\'' && e + 1 < n && is_ident_char(lg[e + 1])) e += 2;
        else break;
      }
      for (size_t k = i; k < e; k++) map->code[ln[k] - 1] = 1;
      i = e;
      continue;
    }
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '\f' && c != '\v') map->code[ln[i] - 1] = 1;
    i++;
  }
  free(lg);
  free(ln);
  if (rc != 0) tmt_ignore_map_free(map);
  return rc;
}

void tmt_ignore_map_free(tmt_ignore_map *map) {
  for (size_t d = 0; d < map->ndir; d++) free(map->dirs[d].item);
  free(map->dirs);
  free(map->line_start);
  free(map->code);
  memset(map, 0, sizeof(*map));
}

void tmt_ignore_map_apply(const tmt_ignore_map *map, size_t start_off, size_t end_off, char *spec, size_t cap) {
  if (map->nlines == 0) return;
  uint32_t first = map_line_of(map, start_off);
  uint32_t last = map_line_of(map, end_off > start_off ? end_off - 1 : start_off);
  /* the line above, when it holds nothing but comments */
  bool above = first > 1 && !map->code[first - 2];
  for (size_t d = 0; d < map->ndir; d++) {
    const tmt_ignore_directive *dir = &map->dirs[d];
    bool overlaps = dir->first_line <= last && dir->last_line >= first;
    bool from_above = above && dir->last_line == first - 1;
    if (!overlaps && !from_above) continue;
    size_t used = strlen(spec), n = strlen(dir->item);
    if (used + (used ? 1 : 0) + n >= cap) continue;
    if (used) spec[used++] = '\x1f';
    memcpy(spec + used, dir->item, n + 1);
  }
}

int tmt_edit_distance(const char *a, const char *b) {
  size_t la = strlen(a), lb = strlen(b);
  if (la > 64 || lb > 64) return 999;
  int dp[65][65];
  for (size_t i = 0; i <= la; i++) dp[i][0] = (int)i;
  for (size_t j = 0; j <= lb; j++) dp[0][j] = (int)j;
  for (size_t i = 1; i <= la; i++) {
    for (size_t j = 1; j <= lb; j++) {
      int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
      int m = dp[i - 1][j] + 1;
      if (dp[i][j - 1] + 1 < m) m = dp[i][j - 1] + 1;
      if (dp[i - 1][j - 1] + cost < m) m = dp[i - 1][j - 1] + cost;
      dp[i][j] = m;
    }
  }
  return dp[la][lb];
}

/* Glob matcher: `**` crosses directories, `*` and `?` stay inside one path component.
 * Backtracking alone is exponential on patterns such as "*a*a*a...b", so every
 * (pattern offset, text offset) pair that failed once is remembered and never retried:
 * the work is bounded by strlen(pattern) * strlen(text) star positions. */
typedef struct {
  const char *pat;
  const char *text;
  size_t text_span; /* strlen(text) + 1 */
  unsigned char *failed; /* bitmap over (pattern offset, text offset) */
} glob_ctx;

static bool glob_failed_before(const glob_ctx *g, const char *p, const char *t) {
  size_t bit = (size_t)(p - g->pat) * g->text_span + (size_t)(t - g->text);
  return (g->failed[bit >> 3] >> (bit & 7u)) & 1u;
}

static void glob_note_failed(glob_ctx *g, const char *p, const char *t) {
  size_t bit = (size_t)(p - g->pat) * g->text_span + (size_t)(t - g->text);
  g->failed[bit >> 3] |= (unsigned char)(1u << (bit & 7u));
}

static bool glob_rec(glob_ctx *g, const char *p, const char *t) {
  const char *p0 = p, *t0 = t;
  if (glob_failed_before(g, p0, t0)) return false;
  while (*p) {
    if (p[0] == '*' && p[1] == '*') {
      while (*p == '*') p++;
      bool has_slash = *p == '/';
      if (has_slash) p++;
      if (!*p) return true;
      for (const char *s = t; ; s++) {
        if ((!has_slash || s == t || s[-1] == '/') && glob_rec(g, p, s)) return true;
        if (!*s) break;
      }
      break;
    } else if (*p == '*') {
      p++;
      for (const char *s = t; ; s++) {
        if (glob_rec(g, p, s)) return true;
        if (!*s || *s == '/') break;
      }
      break;
    } else if (*p == '?') {
      if (!*t || *t == '/') break;
      p++; t++;
    } else {
      if (*p != *t) break;
      p++; t++;
    }
  }
  if (!*p && *t == '\0') return true;
  glob_note_failed(g, p0, t0);
  return false;
}

bool tmt_glob_match(const char *pattern, const char *text) {
  size_t plen = strlen(pattern), tlen = strlen(text);
  /* Inputs are config patterns and project-relative paths; anything larger is not a path */
  if (plen > 8192 || tlen > 8192) return false;
  size_t bits = (plen + 1) * (tlen + 1);
  unsigned char small[512];
  size_t bytes = (bits + 7) / 8;
  unsigned char *map = small;
  if (bytes > sizeof(small)) {
    map = malloc(bytes);
    if (!map) return false;
  }
  memset(map, 0, bytes);
  glob_ctx g = { pattern, text, tlen + 1, map };
  bool matched = glob_rec(&g, pattern, text);
  if (map != small) free(map);
  return matched;
}

static const char *util_strip_dot_slash(const char *p) {
  while (p[0] == '.' && p[1] == '/') p += 2;
  return p;
}

bool tmt_path_matches_pattern(const char *abs_proj, const char *raw_pat, const char *rel_path) {
  if (!raw_pat || !raw_pat[0] || !rel_path) return false;
  const char *pat = util_strip_dot_slash(raw_pat);
  const char *rel = util_strip_dot_slash(rel_path);

  if (abs_proj && abs_proj[0]) {
    char cand[PATH_MAX];
    int n = (raw_pat[0] == '/')
              ? snprintf(cand, sizeof(cand), "%s", raw_pat)
              : snprintf(cand, sizeof(cand), "%s/%s", abs_proj, pat);
    if (n > 0 && (size_t)n < sizeof(cand)) {
      struct stat st;
      if (stat(cand, &st) == 0) {
        char resolved[PATH_MAX];
        if (!realpath(cand, resolved)) return false;
        size_t rlen = strlen(abs_proj);
        if (strncmp(resolved, abs_proj, rlen) != 0 ||
            (resolved[rlen] != '/' && resolved[rlen] != '\0')) {
          return false;
        }
        const char *lit_rel = resolved + rlen;
        if (*lit_rel == '/') lit_rel++;
        if (S_ISREG(st.st_mode)) {
          return strcmp(lit_rel, rel) == 0;
        }
        if (S_ISDIR(st.st_mode)) {
          if (!lit_rel[0]) return true;
          size_t llen = strlen(lit_rel);
          return strcmp(lit_rel, rel) == 0 ||
                 (strncmp(rel, lit_rel, llen) == 0 && rel[llen] == '/');
        }
        return false;
      }
    }
  }

  if (strcmp(pat, rel) == 0 || tmt_glob_match(pat, rel)) return true;
  size_t plen = strlen(pat);
  if (plen > 0 && strncmp(rel, pat, plen) == 0 &&
      (pat[plen - 1] == '/' || rel[plen] == '/')) {
    return true;
  }
  return false;
}

const char *tmt_rule_name(uint32_t rule) {
  switch (rule) {
    case TMT_RULE_CMP_BOUNDARY:    return "comparison-boundary";
    case TMT_RULE_CMP_NEGATION:    return "comparison-negation";
    case TMT_RULE_INT_THRESHOLD:   return "integer-threshold";
    case TMT_RULE_CMP_MARGIN:      return "comparison-margin";
    case TMT_RULE_LOGICAL_OP:      return "logical-op";
    case TMT_RULE_LOGICAL_OPERAND: return "logical-operand";
    case TMT_RULE_COND_CONST:      return "condition-const";
    case TMT_RULE_COND_NEGATE:     return "condition-negate";
    case TMT_RULE_ARITH_OP:        return "arithmetic-op";
    case TMT_RULE_BITWISE_OP:      return "bitwise-op";
    case TMT_RULE_UNARY_OP:        return "unary-op";
    case TMT_RULE_RETURN_VALUE:    return "return-value";
    case TMT_RULE_LOOP_CONTROL:    return "loop-control";
    case TMT_RULE_STMT_REMOVE:     return "statement-remove";
    case TMT_RULE_COMPOUND_ASSIGN: return "compound-assign";
    case TMT_RULE_INC_DEC:         return "inc-dec";
    case TMT_RULE_PR_REVERT:       return "pr-revert";
    case TMT_RULE_MEMCPY_LENGTH:   return "memcpy-length";
    case TMT_RULE_MACRO_SWAP:      return "macro-swap";
    case TMT_RULE_GUARD_OUTCOME:   return "guard-outcome";
    default:                       return "unknown";
  }
}

uint32_t tmt_rule_from_name(const char *name) {
  for (uint32_t r = 1; r <= TMT_RULE_LAST; r++) {
    if (strcmp(name, tmt_rule_name(r)) == 0) return r;
  }
  return 0;
}

const char *tmt_verdict_name(uint32_t v) {
  switch (v) {
    case TMT_V_KILLED:             return "killed";
    case TMT_V_INPUT_GAP:          return "input-gap";
    case TMT_V_ASSERTION_GAP:      return "assertion-gap";
    case TMT_V_SOURCE_SURVIVOR:    return "source-survivor";
    case TMT_V_PROBED_SURVIVOR:    return "probed-survivor";
    case TMT_V_UNTESTED_CHANGE:    return "untested-change";
    case TMT_V_WEAKENED_TEST:      return "weakened-test";
    case TMT_V_UNREACHED:          return "unreached";
    case TMT_V_NON_VIABLE:         return "non-viable";
    case TMT_V_TIMEOUT:            return "timeout";
    case TMT_V_UNSTABLE:           return "unstable";
    case TMT_V_BUILD_ERROR:        return "build-error";
    case TMT_V_ERROR:              return "error";
    case TMT_V_AUDIT_DISAGREEMENT: return "audit-disagreement";
    case TMT_V_IGNORED:            return "ignored";
    case TMT_V_UNEVALUATED:        return "unevaluated";
    default:                       return "unknown";
  }
}

const char *tmt_op_symbol(uint32_t op) {
  switch (op) {
    case TMT_OP_LT: return "<";
    case TMT_OP_LE: return "<=";
    case TMT_OP_GT: return ">";
    case TMT_OP_GE: return ">=";
    case TMT_OP_EQ: return "==";
    case TMT_OP_NE: return "!=";
    default:        return "?";
  }
}

const char *tmt_dom_name(uint32_t dom) {
  switch (dom) {
    case TMT_DOM_I32: return "i32";
    case TMT_DOM_U32: return "u32";
    case TMT_DOM_I64: return "i64";
    case TMT_DOM_U64: return "u64";
    case TMT_DOM_F64: return "f64";
    case TMT_DOM_PTR: return "ptr";
    default:          return "unknown";
  }
}

void tmt_format_literal(uint32_t dom, uint64_t val_u64, char *out, size_t out_cap) {
  if (dom == TMT_DOM_I32) {
    int32_t v = (int32_t)(int64_t)val_u64;
    if (v == INT32_MIN) snprintf(out, out_cap, "(-2147483647 - 1)");
    else snprintf(out, out_cap, "%" PRId32, v);
  } else if (dom == TMT_DOM_U32) {
    uint32_t v = (uint32_t)val_u64;
    snprintf(out, out_cap, "%" PRIu32 "U", v);
  } else if (dom == TMT_DOM_I64) {
    int64_t v = (int64_t)val_u64;
    if (v == INT64_MIN) snprintf(out, out_cap, "(-9223372036854775807LL - 1LL)");
    else snprintf(out, out_cap, "%" PRId64 "LL", v);
  } else if (dom == TMT_DOM_U64) {
    snprintf(out, out_cap, "%" PRIu64 "ULL", val_u64);
  } else {
    snprintf(out, out_cap, "%" PRIu64, val_u64);
  }
}

void tmt_site_list_free(tmt_site_list *list) {
  free(list->items);
  free(list->macro_lines);
  memset(list, 0, sizeof(*list));
}

int tmt_site_list_push(tmt_site_list *list, const tmt_site *s) {
  if (list->count >= list->cap) {
    size_t ncap = list->cap ? list->cap * 2 : 64;
    tmt_site *p = (tmt_site *)realloc(list->items, ncap * sizeof(tmt_site));
    if (!p) return -1;
    list->items = p;
    list->cap = ncap;
  }
  list->items[list->count++] = *s;
  return 0;
}

void tmt_mutant_list_free(tmt_mutant_list *list) {
  free(list->items);
  memset(list, 0, sizeof(*list));
}

int tmt_mutant_list_push(tmt_mutant_list *list, const tmt_mutant *m) {
  if (list->count >= list->cap) {
    size_t ncap = list->cap ? list->cap * 2 : 128;
    tmt_mutant *p = (tmt_mutant *)realloc(list->items, ncap * sizeof(tmt_mutant));
    if (!p) return -1;
    list->items = p;
    list->cap = ncap;
  }
  list->items[list->count++] = *m;
  return 0;
}

double tmt_now_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void tmt_compute_mutant_id(const char *file, const char *fn, const char *expr,
                           uint32_t occ, const char *rule, const char *repl,
                           char out_id[32]) {
  /* Match the sidecar representation without touching source text or offsets. */
  char original[sizeof(((tmt_mutant *)0)->original)];
  char replacement[sizeof(((tmt_mutant *)0)->replacement)];
  tmt_sanitize_terminal(expr, original, sizeof(original));
  tmt_sanitize_terminal(repl, replacement, sizeof(replacement));
  tmt_strbuf sb;
  sb_init(&sb);
  sb_appendf(&sb, "%s|%s|%s|%u|%s|%s",
             file ? file : "", fn ? fn : "", original,
             occ, rule ? rule : "", replacement);
  char hex[65];
  tmt_sha256_hex((const uint8_t *)sb.data, sb.len, hex);
  sb_free(&sb);
  memcpy(out_id, hex, 16);
  out_id[16] = '\0';
}
