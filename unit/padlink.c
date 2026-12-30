/* padlink.c - the phone as controller: this unit calls the phone (PadLink v1, protocol.md).
 *
 * The unit drops inbound connections unit-wide, so the direction is the one SensusAndroidAutoPlus
 * proved on real cars: runtime-load ws2.dll, find the phone as the default gateway of the hotspot the
 * car joined, connect out with TCP_NODELAY, and let fwpuclnt.dll permit our own connect through the
 * unit's firewall from user mode (the hard-permit flag, or the unit's own block still wins).
 *
 * Everything the phone sends during play is one 16-byte INPUT; the library diffs it against what it
 * holds and presses only what changed, so a lost message heals on the next. No JSON is read here:
 * the manifest rides out as the bytes of the file it was bundled in. Paths and numbers are built by
 * hand - this file takes nothing but the unit's own imports, so a port only copies it in. */
#include <ihu/ihu.h>
#include "padlink.h"

#define PORT 47388
#define CHUNK 4096
#define TRY_AGAIN 3000                /* how long before the phone is looked for again */
#define WELCOME_AFTER 2000            /* the phone must introduce itself, or it is not ours */
#define LAY_AFTER 400                 /* this long after the hello it may still answer LAYOUT_HAVE */
#define GONE_AFTER 6000               /* no word at all: the controller is gone, lift everything */
#define PNG_MAX (256 * 1024)
#define MAN_MAX 4096
#define FIONBIO 0x8004667Eu
#define NONE 0xFFFFFFFFu

enum { M_HELLO = 1, M_LAY_HEAD = 2, M_LAY_CHUNK = 3, M_LAY_READY = 4, M_LAY_DONE = 5, M_LAY_MAN = 6, M_BYE = 15,
       M_WELCOME = 32, M_LAY_HAVE = 33, M_INPUT = 34 };

typedef struct { DWORD count, s[64]; } fdset;
typedef struct { WORD family, port; DWORD ip; DWORD zero[2]; } address;

static struct {
  int tried, ok;
  int (*startup)(WORD, void *), (*error)(void);
  DWORD (*socket)(int, int, int);
  int (*connect)(DWORD, const void *, int), (*send)(DWORD, const void *, int, int), (*recv)(DWORD, void *, int, int), (*close)(DWORD);
  int (*select)(int, fdset *, fdset *, fdset *, const long *), (*ioctl)(DWORD, long, DWORD *), (*option)(DWORD, int, int, const void *, int), (*get_option)(DWORD, int, int, void *, int *);
  DWORD (*adapters)(void *, DWORD *);
} n;

static DWORD sock = NONE;
static padlink_button_fn button_cb;
static char app_name[40], console_name[40];
static char game_name[128];                                   /* written from the GUI thread, read on the pad thread */
static volatile int active;
static volatile short axes[4];
static unsigned held;                                         /* the bits this library holds down (pad thread only) */

/* the skin to offer, as files under the app's folder; the thread owns what it reads from them */
static char lay_json_name[128], lay_png_name[128];
static volatile int lay_dirty;
static unsigned char *png; static DWORD png_len;
static unsigned char *man; static DWORD man_len;
static unsigned char lay_md5[16]; static int lay_known, lay_done;
static unsigned char have_md5[16]; static int have_ok;       /* the LAYOUT_HAVE of the phone, kept for the moment we can compare */

static unsigned last_try, connect_at, welcomed_at, last_word;
static int welcomed;
static unsigned char stream[16384]; static DWORD stream_len;

static unsigned now_ms(void) { return GetTickCount(); }

/* ---- the little string helpers: no stdio in here ---- */

static char *put(char *d, const char *s) { while (*s) *d++ = *s++; return d; }

static char *put_dec(char *d, unsigned v)
{
  char t[12]; int k = 0;
  do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
  while (k) *d++ = t[--k];
  return d;
}

static char *put_json(char *d, const char *end, const char *key, const char *val)   /* "key":"val", the worst escaped */
{
  d = put(d, "\""); d = put(d, key); d = put(d, "\":\"");
  for (; *val && d < end - 6; val++) { if (*val == '"' || *val == '\\') *d++ = '\\'; *d++ = *val; }
  return put(d, "\"");
}

static void wjoin(wchar_t *d, int cap, const wchar_t *a, const char *ascii)   /* dir + a narrow name */
{
  int i = 0;
  while (*a && i < cap - 2) d[i++] = *a++;
  for (; *ascii && i < cap - 1; ascii++) d[i++] = (wchar_t)(unsigned char)*ascii;
  d[i] = 0;
}

static int same16(const unsigned char *a, const unsigned char *b)
{
  for (int i = 0; i < 16; i++) if (a[i] != b[i]) return 0;
  return 1;
}

/* ---- MD5 of RFC 1321, small and on its own: the key the phone caches the skin under ---- */

static const DWORD md5_k[64] = {
  0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
  0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
  0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
  0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
  0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
  0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
  0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
  0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
static const int md5_r[64] = {
  7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
  5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };

static void md5(const unsigned char *data, DWORD len, unsigned char out[16])
{
  DWORD a = 0x67452301u, b = 0xefcdab89u, c = 0x98badcfeu, d = 0x10325476u;
  DWORD blocks = (len + 8) / 64 + 1;                          /* the message, then 0x80, zeroes, the bit count */
  for (DWORD bl = 0; bl < blocks; bl++) {
    unsigned char blk[64]; DWORD w[16];
    for (int i = 0; i < 64; i++) {
      DWORD at = bl * 64 + (DWORD)i;
      blk[i] = at < len ? data[at] : 0;
    }
    if (len >= bl * 64 && len < bl * 64 + 64) blk[len - bl * 64] = 0x80;
    if (bl == blocks - 1) {
      unsigned long long bits = (unsigned long long)len * 8;
      for (int i = 0; i < 8; i++) blk[56 + i] = (unsigned char)(bits >> 8 * i);
    }
    for (int i = 0; i < 16; i++)
      w[i] = (DWORD)blk[4 * i] | (DWORD)blk[4 * i + 1] << 8 | (DWORD)blk[4 * i + 2] << 16 | (DWORD)blk[4 * i + 3] << 24;
    DWORD oa = a, ob = b, oc = c, od = d;
    for (int i = 0; i < 64; i++) {
      DWORD f, g;
      if (i < 16) { f = (b & c) | (~b & d); g = (DWORD)i; }
      else if (i < 32) { f = (d & b) | (~d & c); g = (DWORD)(5 * i + 1) % 16; }
      else if (i < 48) { f = b ^ c ^ d; g = (DWORD)(3 * i + 5) % 16; }
      else { f = c ^ (b | ~d); g = (DWORD)(7 * i) % 16; }
      DWORD t = d; d = c; c = b;
      DWORD x = a + f + md5_k[i] + w[g];
      b = b + ((x << md5_r[i]) | (x >> (32 - md5_r[i])));
      a = t;
    }
    a += oa; b += ob; c += oc; d += od;
  }
  DWORD v[4] = { a, b, c, d };
  for (int i = 0; i < 16; i++) out[i] = (unsigned char)(v[i / 4] >> 8 * (i % 4));
}

/* ---- the unit's firewall: leave for our own connection (Windows Filtering Platform of CE 7),
 *  from SensusAndroidAutoPlus's firewall.c, which runs on a car: hard permit, dynamic session ---- */

typedef struct { DWORD a; WORD b, c; BYTE d[8]; } fw_guid;
typedef struct { DWORD type; union { DWORD u; const void *p; } v; } fw_value;
typedef struct { fw_guid field; DWORD match; fw_value value; } fw_cond;
typedef struct {
  fw_guid key; const wchar_t *name, *text; DWORD flags; const void *provider; DWORD blob[2];
  fw_guid layer, sublayer; fw_value weight; DWORD nconds; fw_cond *conds; DWORD action; fw_guid callout;
  DWORD pad; DWORD context[4]; void *reserved; DWORD pad2; DWORD id[2]; fw_value effective;
} fw_filter;
typedef struct { fw_guid key; const wchar_t *name, *text; DWORD flags; const void *provider; DWORD blob[2]; WORD weight, pad; } fw_sublayer;
typedef struct { fw_guid key; const wchar_t *name, *text; DWORD flags, wait, pid; const void *sid; const wchar_t *user; BOOL kernel; } fw_session;
typedef char fw_check[sizeof(fw_cond) == 28 && sizeof(fw_filter) == 152 && sizeof(fw_sublayer) == 44 && sizeof(fw_session) == 48 ? 1 : -1];

static const fw_guid LAYER_CONNECT_V4 = { 0xc38d57d1, 0x05a7, 0x4c33, { 0x90, 0x4f, 0x7f, 0xbc, 0xee, 0xe6, 0x0e, 0x82 } };
static const fw_guid COND_PROTOCOL = { 0x3971ef2b, 0x623e, 0x4f9a, { 0x8c, 0xb1, 0x6e, 0x79, 0xb8, 0x06, 0xb9, 0xa7 } };
static const fw_guid COND_REMOTE_PORT = { 0xc35a604d, 0xd22b, 0x4e1a, { 0x91, 0xb4, 0x68, 0xf6, 0x74, 0xee, 0x67, 0x4b } };
static const fw_guid OUR_SUBLAYER = { 0x5d0b7c46, 0x93e1, 0x4a58, { 0xb7, 0x21, 0x41, 0x41, 0x50, 0x52, 0x4f, 0xda } };

static DWORD firewall_permit(void)
{
  typedef DWORD (*open_fn)(const wchar_t *, DWORD, void *, const void *, HANDLE *);
  typedef DWORD (*layer_fn)(HANDLE, const fw_sublayer *, void *);
  typedef DWORD (*filter_fn)(HANDLE, const fw_filter *, void *, void *);
  static const DWORD high[2] = { 0xffffffffu, 0xffffffffu };
  static const wchar_t name[] = L"PadLink";
  static HANDLE engine;                                        /* open: the rule is in force */
  if (engine) return 0;
  HANDLE d = LoadLibraryW(L"fwpuclnt.dll");
  open_fn open_it = (open_fn)GetProcAddressW(d, L"FwpmEngineOpen0");
  layer_fn add_layer = (layer_fn)GetProcAddressW(d, L"FwpmSubLayerAdd0");
  filter_fn add_rule = (filter_fn)GetProcAddressW(d, L"FwpmFilterAdd0");
  if (!open_it || !add_layer || !add_rule) return 0xFFFFFFFFu;
  static fw_session session; static fw_sublayer layer; static fw_filter rule; static fw_cond when[2];
  DWORD id[2] = { 0, 0 };
  DWORD e = open_it(0, 10, 0, &session, &engine);
  if (e) { engine = 0; ihu_log(L"[pad] the firewall cannot be spoken to: %x", e); return e; }
  layer.key = OUR_SUBLAYER; layer.name = layer.text = name; layer.weight = 0xffff;
  e = add_layer(engine, &layer, 0);
  if (e == 0x80320009u) e = 0;                                 /* there already */
  if (!e) {
    when[0].field = COND_PROTOCOL; when[0].value.type = 1; when[0].value.v.u = 6;
    when[1].field = COND_REMOTE_PORT; when[1].value.type = 2; when[1].value.v.u = PORT;
    rule.name = rule.text = name;
    rule.flags = 8;                                            /* FWPM_FILTER_FLAG_CLEAR_ACTION_RIGHT */
    rule.layer = LAYER_CONNECT_V4; rule.sublayer = OUR_SUBLAYER;
    rule.weight.type = 4; rule.weight.v.p = high;
    rule.nconds = 2; rule.conds = when;
    rule.action = 0x1002;
    e = add_rule(engine, &rule, 0, id);
  }
  ihu_log(L"[pad] leave for connections to port %d: %x (0 is good)", PORT, e);
  if (e) { typedef DWORD (*close_fn)(HANDLE); close_fn close_it = (close_fn)GetProcAddressW(d, L"FwpmEngineClose0"); if (close_it) close_it(engine); engine = 0; }
  return e;
}

/* ---- the network, as SensusAndroidAutoPlus proved it on a car ---- */

static int load(void)
{
  static unsigned char wsa_data[1024];
  if (n.tried) return n.ok;
  n.tried = 1;
  HANDLE w = LoadLibraryW(L"ws2.dll"), i = LoadLibraryW(L"iphlpapi.dll");
  n.startup = (int (*)(WORD, void *))GetProcAddressW(w, L"WSAStartup"); n.error = (int (*)(void))GetProcAddressW(w, L"WSAGetLastError");
  n.socket = (DWORD (*)(int, int, int))GetProcAddressW(w, L"socket"); n.connect = (int (*)(DWORD, const void *, int))GetProcAddressW(w, L"connect");
  n.send = (int (*)(DWORD, const void *, int, int))GetProcAddressW(w, L"send"); n.recv = (int (*)(DWORD, void *, int, int))GetProcAddressW(w, L"recv");
  n.close = (int (*)(DWORD))GetProcAddressW(w, L"closesocket"); n.select = (int (*)(int, fdset *, fdset *, fdset *, const long *))GetProcAddressW(w, L"select");
  n.ioctl = (int (*)(DWORD, long, DWORD *))GetProcAddressW(w, L"ioctlsocket"); n.option = (int (*)(DWORD, int, int, const void *, int))GetProcAddressW(w, L"setsockopt");
  n.get_option = (int (*)(DWORD, int, int, void *, int *))GetProcAddressW(w, L"getsockopt");
  n.adapters = (DWORD (*)(void *, DWORD *))GetProcAddressW(i, L"GetAdaptersInfo");
  if (!n.startup || !n.error || !n.socket || !n.connect || !n.send || !n.recv || !n.close || !n.select || !n.ioctl || !n.option || !n.get_option) return 0;
  n.ok = !n.startup(0x0202, wsa_data);
  if (!n.ok) ihu_log(L"[pad] the network cannot be opened");
  return n.ok;
}

static int parse(const char *t, DWORD *ip)                    /* "1.2.3.4", in the order of the network */
{
  DWORD out = 0;
  for (int i = 0; i < 4; i++) {
    DWORD v = 0; int d = 0;
    for (; *t >= '0' && *t <= '9'; t++, d++) v = v * 10 + (DWORD)(*t - '0');
    if (!d || d > 3 || v > 255 || *t != (i < 3 ? '.' : 0)) return 0;
    if (i < 3) t++;
    out |= v << 8 * i;
  }
  *ip = out;
  return out != 0;
}

/* the gateways of the networks the unit is in; the phone runs the one the car joined (AA+'s net.c) */
static int gateways(DWORD *ip, int most)
{
  static unsigned char b[16384];
  DWORD size = sizeof b;
  int count = 0, left = 24;
  if (!n.adapters || n.adapters(b, &size)) return 0;
  for (const unsigned char *a = b; a && left--; a = *(unsigned char *const *)(const void *)a) {  /* IP_ADAPTER_INFO */
    DWORD g = 0;
    parse((const char *)a + 0x1D8, &g);
    if (g && count < most) ip[count++] = g;
  }
  return count;
}

static int ready_to(DWORD s, int write, unsigned ms)          /* 1 ready, 0 not yet, -1 error */
{
  fdset a = { 1, { s } }, bad = { 1, { s } };
  long t[2] = { (long)(ms / 1000), (long)(ms % 1000 * 1000) };
  int r = n.select(0, write ? 0 : &a, write ? &a : 0, &bad, t);
  return r < 0 || (r && !a.count) ? -1 : r > 0;
}

static DWORD try_to(DWORD ip, int *why)
{
  address a = { 2, (WORD)(PORT >> 8 | (PORT & 255) << 8), ip, { 0, 0 } };
  DWORD on = 1;
  DWORD s = n.socket(2, 1, 6);
  *why = 0;
  if (s == NONE) { *why = n.error(); return NONE; }
  n.ioctl(s, (long)FIONBIO, &on);
  if (n.connect(s, &a, 16)) {
    *why = n.error();
    if (*why == 10035) {                                       /* under way */
      int r = ready_to(s, 1, 2500), e = 0, len = 4;
      *why = r > 0 ? 0 : -2;
      if (r) { if (!n.get_option(s, 0xFFFF, 0x1007, &e, &len) && e) *why = e; else if (r < 0) *why = -3; }
    }
  }
  if (*why) { n.close(s); return NONE; }
  int one = 1;
  n.option(s, 6, 1, &one, 4);                                  /* TCP_NODELAY: a press must not wait for more */
  return s;
}

/* ---- the app's own files: the skin, and the address of a phone that is no gateway ---- */

static void app_dir(wchar_t *out, int cap)                    /* "<...>\\app\\" of this program */
{
  int n2 = (int)GetModuleFileNameW(0, out, (DWORD)cap - 4);
  while (n2 > 0 && out[n2 - 1] != L'\\') n2--;
  out[n2] = 0;
}

static int read_whole(const char *rel, unsigned char **buf, DWORD *len, DWORD cap)
{
  wchar_t path[340], dir[300];
  app_dir(dir, 300);
  wjoin(path, 340, dir, rel);
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
  if (h == INVALID_HANDLE_VALUE) return 0;
  DWORD size = GetFileSize(h, 0), got = 0;
  if (size == 0xFFFFFFFFu || size == 0 || size > cap) { CloseHandle(h); return 0; }
  unsigned char *p = (unsigned char *)LocalAlloc(0, size);
  if (!p || !ReadFile(h, p, size, &got, 0) || got != size) { if (p) LocalFree(p); CloseHandle(h); return 0; }
  CloseHandle(h);
  *buf = p; *len = size;
  return 1;
}

static int read_ip_at(const wchar_t *path, DWORD *ip)          /* a file holding one plain a.b.c.d */
{
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
  if (h == INVALID_HANDLE_VALUE) return 0;
  char t[24]; DWORD got = 0;
  BOOL ok = ReadFile(h, t, sizeof t - 1, &got, 0);
  CloseHandle(h);
  if (!ok || !got) return 0;
  t[got] = 0;
  for (DWORD i = 0; i < got; i++) if (t[i] == '\r' || t[i] == '\n') { t[i] = 0; break; }
  return parse(t, ip);
}

static int phone_file(DWORD *ip)                              /* data\padlink.txt: a phone to dial by name */
{
  wchar_t path[340], dir[300];
  app_dir(dir, 300);
  wjoin(path, 340, dir, "data\\padlink.txt");
  return read_ip_at(path, ip);
}

/* the same answer on a stick: "PadLink-server.txt" in the root of a game stick tells every PadLink
 * app on the unit which phone to dial, for the networks where the phone is no gateway (Moon
 * Probe's stick lane); re-read on every redial, so dropping the file works without a restart */
static int phone_stick(DWORD *ip)
{
  WIN32_FIND_DATAW fd;
  HANDLE e = FindFirstFileW(L"\\UH*", &fd);
  if (e == INVALID_HANDLE_VALUE) return 0;
  do {
    wchar_t path[340];
    wsprintfW(path, L"\\%s\\PadLink-server.txt", fd.cFileName);
    if (read_ip_at(path, ip)) { FindClose(e); return 1; }
  } while (FindNextFileW(e, &fd));
  FindClose(e);
  return 0;
}

/* ---- frames ---- */

static int send_all(const unsigned char *p, int len)
{
  while (len > 0) {
    int r = ready_to(sock, 1, 1000);
    if (r <= 0) return 0;
    int k = n.send(sock, p, len, 0);
    if (k <= 0) return 0;
    p += k; len -= k;
  }
  return 1;
}

static int send_frame(int type, const void *payload, int len)
{
  unsigned char head[4];
  head[0] = (unsigned char)type; head[1] = (unsigned char)(type >> 8);
  head[2] = (unsigned char)len; head[3] = (unsigned char)(len >> 8);
  return send_all(head, 4) && (!len || send_all((const unsigned char *)payload, len));
}

static void lift_all(void)
{
  for (int i = 0; i < 16; i++) if (held & (1u << i)) { held &= ~(1u << i); if (button_cb) button_cb(i, 0); }
  for (int i = 0; i < 4; i++) __atomic_store_n(&axes[i], 0, __ATOMIC_RELAXED);
}

static void reset_link(void)
{
  if (sock != NONE) { n.close(sock); sock = NONE; }
  if (active) { active = 0; lift_all(); }
  welcomed = 0; lay_done = have_ok = 0;
  connect_at = welcomed_at = last_word = 0;
  stream_len = 0;
}

static void drop(const wchar_t *why)
{
  reset_link();
  ihu_log(why);
}

static void send_hello(void)
{
  char j[512], *d = j, *end = j + sizeof j - 8;
  d = put(d, "{\"proto\":1,");
  d = put_json(d, end, "app", app_name); *d++ = ',';
  d = put_json(d, end, "console", console_name); *d++ = ',';
  d = put_json(d, end, "game", game_name);
  d = put(d, "}");
  send_frame(M_HELLO, j, (int)(d - j));
}

static void send_layout(int force)
{
  if (lay_dirty || !lay_known) {                               /* read the files anew: the first time, or after a swap */
    unsigned char *p = 0, *m = 0; DWORD plen = 0, mlen = 0;
    lay_dirty = 0;
    if (read_whole(lay_png_name, &p, &plen, PNG_MAX) && read_whole(lay_json_name, &m, &mlen, MAN_MAX)) {
      unsigned char *both = (unsigned char *)LocalAlloc(0, plen + mlen);
      if (!both) { LocalFree(p); LocalFree(m); lay_known = 0; lay_done = 1; return; }
      for (DWORD i = 0; i < plen; i++) both[i] = p[i];
      for (DWORD i = 0; i < mlen; i++) both[plen + i] = m[i];
      md5(both, plen + mlen, lay_md5);
      LocalFree(both);
      if (png) LocalFree(png); if (man) LocalFree(man);
      png = p; man = m; png_len = plen; man_len = mlen;
      lay_known = 1;
    } else {
      if (p) LocalFree(p); if (m) LocalFree(m);
      lay_known = 0;
      ihu_log(L"[pad] the controller skin cannot be read");
    }
  }
  lay_done = 1;
  if (!lay_known) return;
  if (have_ok && !force && same16(have_md5, lay_md5)) { send_frame(M_LAY_READY, 0, 0); ihu_log(L"[pad] the phone has the skin already"); return; }
  have_ok = 0;
  char head[64], *d = head;
  d = put(d, "{\"mime\":\"image/png\",\"size\":");
  d = put_dec(d, png_len);
  d = put(d, ",\"manifest\":");
  d = put_dec(d, man_len);
  d = put(d, "}");
  if (!send_frame(M_LAY_HEAD, head, (int)(d - head))) { drop(L"[pad] the skin could not be offered"); return; }
  if (!send_frame(M_LAY_MAN, man, (int)man_len)) { drop(L"[pad] the skin could not be offered"); return; }
  for (DWORD at = 0; at < png_len; at += CHUNK) {              /* the picture in pieces the socket likes */
    int n2 = (int)(png_len - at < CHUNK ? png_len - at : CHUNK);
    if (!send_frame(M_LAY_CHUNK, png + at, n2)) { drop(L"[pad] the skin could not be sent"); return; }
    Sleep(2);
  }
  send_frame(M_LAY_DONE, 0, 0);
  ihu_log(L"[pad] the skin is with the phone");
}

static void on_input(const unsigned char *p)                  /* the 16-byte INPUT of protocol.md */
{
  unsigned buttons = (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
  for (int i = 0; i < 4; i++) {
    int v = (int)(short)((unsigned)p[4 + 2 * i] | (unsigned)p[5 + 2 * i] << 8);
    __atomic_store_n(&axes[i], (short)v, __ATOMIC_RELAXED);
  }
  for (int i = 0; i < 16; i++) {
    int want = (int)((buttons >> i) & 1), have = (int)((held >> i) & 1);
    if (want != have) { held = want ? held | (1u << i) : held & ~(1u << i); if (button_cb) button_cb(i, want); }
  }
  if (!active) { active = 1; ihu_log(L"[pad] the phone is the controller now"); }
}

static void feed(void)
{
  for (;;) {
    if (stream_len < 4) return;
    unsigned type = (unsigned)stream[0] | (unsigned)stream[1] << 8;
    unsigned len = (unsigned)stream[2] | (unsigned)stream[3] << 8;
    if (len > CHUNK + 512) { drop(L"[pad] the phone sent a frame too big"); return; }
    if (stream_len < 4 + len) return;                          /* keep it for the next read */
    const unsigned char *p = stream + 4;
    last_word = now_ms();
    if (type == M_WELCOME) {
      wchar_t w[80]; int i = 0;
      for (; i < (int)len && i < 78; i++) w[i] = p[i] >= 32 && p[i] < 127 ? (wchar_t)p[i] : L'?';
      w[i] = 0;
      welcomed = 1; welcomed_at = now_ms(); connect_at = 0;
      ihu_log(L"[pad] the phone says hello: %s", w);
    } else if (type == M_LAY_HAVE && len >= 16) {
      have_ok = 1;
      for (int i = 0; i < 16; i++) have_md5[i] = p[i];
    } else if (type == M_INPUT && len >= 16) {
      on_input(p);
    } else if (type == M_BYE) {
      drop(L"[pad] the phone said good-bye");
      return;
    }
    DWORD left = stream_len - 4 - len;
    for (DWORD i = 0; i < left; i++) stream[i] = stream[4 + len + i];
    stream_len = left;
  }
}

/* ---- the thread ---- */

static unsigned last_why;

static void try_open(void)
{
  DWORD ip[6];
  int count = 0, why = 0;
  if (phone_stick(&ip[0])) count = 1;                           /* an address on the stick beats everything */
  else if (phone_file(&ip[0])) count = 1;                       /* an address on paper beats a guess */
  else count = gateways(ip, 6);
  for (int i = 0; i < count; i++) {
    DWORD s = try_to(ip[i], &why);
    if (s != NONE) {
      sock = s;
      connect_at = last_word = now_ms();
      ihu_log(L"[pad] the phone has answered");
      send_hello();
      return;
    }
    if (why != (int)last_why) { last_why = (unsigned)why; ihu_log(L"[pad] the phone is not there yet (error %d)", why); }
  }
}

static DWORD pad_thread(void *unused)
{
  int firewalled = 0, fw_tries = 0;
  (void)unused;
  for (;;) {
    if (!load()) { Sleep(2000); continue; }                    /* a unit without ws2: no pad, no fuss */
    if (!firewalled && fw_tries < 5) { fw_tries++; firewalled = firewall_permit() == 0; }
    if (sock == NONE) {
      if (now_ms() - last_try >= TRY_AGAIN) { last_try = now_ms(); try_open(); }
      Sleep(200);
      continue;
    }
    if (stream_len >= sizeof stream) { drop(L"[pad] the phone sent a wall of bytes"); continue; }
    int r = ready_to(sock, 0, 200);
    if (r < 0) { drop(L"[pad] the line to the phone has ended"); continue; }
    if (r > 0) {
      int k = n.recv(sock, stream + stream_len, (int)(sizeof stream - stream_len), 0);
      if (k > 0) { stream_len += (DWORD)k; feed(); if (sock == NONE) continue; }
      else if (k == 0 || (k < 0 && n.error() != 10035)) { drop(L"[pad] the line to the phone has ended"); continue; }
    }
    if (sock != NONE && connect_at && now_ms() - connect_at > WELCOME_AFTER) { drop(L"[pad] the phone did not introduce itself"); continue; }
    if (sock != NONE && welcomed && !lay_done && (have_ok || now_ms() - welcomed_at > LAY_AFTER)) send_layout(0);
    if (sock != NONE && welcomed && lay_done && lay_dirty) send_layout(1);   /* a skin swapped mid-game */
    if (sock != NONE && last_word && now_ms() - last_word > GONE_AFTER) { drop(L"[pad] the phone has gone quiet"); continue; }
  }
}

/* ---- the outside ---- */

void padlink_start(const char *app, const char *console, padlink_button_fn on_button)
{
  int i = 0;
  button_cb = on_button;
  for (; app[i] && i < 38; i++) app_name[i] = app[i]; app_name[i] = 0;
  for (i = 0; console[i] && i < 38; i++) console_name[i] = console[i]; console_name[i] = 0;
  DWORD id;
  HANDLE th = CreateThread(0, 64 * 1024, pad_thread, 0, 0x10000 /* STACK_SIZE_PARAM_IS_A_RESERVATION */, &id);
  if (th) CloseHandle(th);
  else ihu_log(L"[pad] the pad thread cannot start, error %u", GetLastError());
}

void padlink_set_layout(const char *json_file, const char *png_file)
{
  int i = 0;
  for (; json_file[i] && i < 126; i++) lay_json_name[i] = json_file[i]; lay_json_name[i] = 0;
  for (i = 0; png_file[i] && i < 126; i++) lay_png_name[i] = png_file[i]; lay_png_name[i] = 0;
  lay_known = 0;
  lay_dirty = 1;
}

void padlink_set_game(const char *name)
{
  char fresh[128];
  int i = 0;
  for (; name[i] && i < 126; i++) fresh[i] = name[i];
  fresh[i] = 0;
  for (i = 0; i <= 126; i++) game_name[i] = fresh[i];
  game_name[127] = 0;
  if (sock != NONE && welcomed) send_hello();                  /* the phone shows what is playing now */
}

int padlink_active(void) { return __atomic_load_n(&active, __ATOMIC_RELAXED); }

int padlink_axis(int i) { return i >= 0 && i < 4 ? (int)__atomic_load_n(&axes[i], __ATOMIC_RELAXED) : 0; }
