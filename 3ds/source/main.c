// Nedflix for the New 3DS / New 2DS XL: browse the library, play over the home network.
// The server does all the work (/api/video-transcode?profile=3ds): video arrives as raw
// H.264 Annex B, 240x400 pre-rotated, decoded by MVD straight into the top framebuffer;
// audio arrives as a separate WAV IMA-ADPCM stream, played through ndsp. Audio is the clock.
// Each stream has a reader thread filling a big ring, so wifi hiccups don't stall playback.
// Config: sdmc:/3ds/nedflix.cfg with lines  server=192.168.1.10:3000  and  token=<LAN_TOKEN>.
#include <3ds.h>
#include <arpa/inet.h>
#include <malloc.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define FPS 24
#define SEEK 30
#define VBPS 55000    // video bytes/s (440k)
#define ABPS 24200    // audio bytes/s (IMA 24 kHz stereo, 1024-byte blocks of 1017 frames)
#define PRE_S 3       // seconds buffered before playback starts
#define REBUF_S 2     // seconds refilled after the buffer runs dry

static char host[128] = "192.168.1.10", token[128] = "";
static int port = 3000;

// ---- drawing: both screens are rotated framebuffers; top RGB565 400x240, bottom BGR8 320x240 ----
#define C_BG 0x12161b
#define C_PANEL 0x1c232b
#define C_LINE 0x2a333d
#define C_ACC 0xfb7159
#define C_TXT 0xe8eaed
#define C_DIM 0x8a94a0
#define C_SCOPE 0x3ddc84

typedef struct { u8 *fb; int w, bpp; } Canvas;
static const u8 *font;

static Canvas canvas(gfxScreen_t s) {
	Canvas c = { gfxGetFramebuffer(s, GFX_LEFT, NULL, NULL), s == GFX_TOP ? 400 : 320, s == GFX_TOP ? 2 : 3 };
	return c;
}

static inline void px(Canvas *c, int x, int y, u32 rgb) {
	if ((unsigned)x >= (unsigned)c->w || (unsigned)y >= 240) return;
	u8 *p = c->fb + (x * 240 + 239 - y) * c->bpp;
	if (c->bpp == 3) { p[0] = rgb; p[1] = rgb >> 8; p[2] = rgb >> 16; }
	else *(u16 *)p = ((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x7e0) | ((rgb >> 3) & 0x1f);
}

static void rect(Canvas *c, int x, int y, int w, int h, u32 rgb) {
	for (int i = x; i < x + w; i++)
		for (int j = y; j < y + h; j++) px(c, i, j, rgb);
}

// 8x8 console font, scaled; returns the x after the text. Clips at maxx.
static int text(Canvas *c, int x, int y, const char *s, u32 rgb, int sc, int maxx) {
	for (; *s && x + 8 * sc <= maxx; s++, x += 8 * sc) {
		unsigned ch = (u8)*s;
		if (ch >= 128) ch = '?';
		const u8 *g = font + ch * 8;
		for (int r = 0; r < 8; r++)
			for (int b = 0; b < 8; b++)
				if (g[r] & (0x80 >> b)) {
					if (sc == 1) px(c, x + b, y + r, rgb);
					else rect(c, x + b * sc, y + r * sc, sc, sc, rgb);
				}
	}
	return x;
}

static int tlen(const char *s, int sc) { return strlen(s) * 8 * sc; }

// Word-wrapped text; returns the y below it.
static int wrap(Canvas *c, int x, int y, int w, const char *s, u32 rgb, int maxlines) {
	char line[64]; int cols = w / 8, n = 0;
	while (*s && n < maxlines) {
		int len = strlen(s), k = len < cols ? len : cols;
		if (k < len) { int sp = k; while (sp > 0 && s[sp] != ' ') sp--; if (sp > 0) k = sp; }
		snprintf(line, sizeof line, "%.*s", k, s);
		text(c, x, y, line, rgb, 1, x + w);
		s += k; while (*s == ' ') s++;
		y += 11; n++;
	}
	return y;
}

static void fmt_time(char *o, int t) {
	if (t < 0) t = 0;
	if (t >= 3600) sprintf(o, "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
	else sprintf(o, "%d:%02d", t / 60, t % 60);
}

static void header(Canvas *c, const char *right) {
	rect(c, 0, 0, c->w, 20, C_PANEL);
	rect(c, 0, 20, c->w, 1, C_ACC);
	text(c, 6, 6, "NEDFLIX", C_ACC, 1, c->w);
	if (right) text(c, 70, 6, right, C_DIM, 1, c->w - 4);
}

static void message(const char *a, const char *b) {   // full bottom-screen notice
	Canvas c = canvas(GFX_BOTTOM);
	rect(&c, 0, 0, 320, 240, C_BG);
	header(&c, NULL);
	wrap(&c, 12, 90, 296, a, C_TXT, 4);
	if (b) wrap(&c, 12, 140, 296, b, C_DIM, 6);
	gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
}

// ---- tiny HTTP/1.0 over BSD sockets (httpc is slower and can't stream an endless body) ----
typedef struct { int fd; u8 buf[8192]; int pos, len; float duration; } Conn;

static void urlenc(char *out, const char *in) {
	static const char hex[] = "0123456789ABCDEF";
	for (; *in; in++) {
		unsigned char c = *in;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~/", c)) *out++ = c;
		else { *out++ = '%'; *out++ = hex[c >> 4]; *out++ = hex[c & 15]; }
	}
	*out = 0;
}

static int conn_read(Conn *c, void *dst, int n) {   // returns bytes read, 0 on EOF
	if (c->pos == c->len) {
		c->len = recv(c->fd, c->buf, sizeof c->buf, 0);
		c->pos = 0;
		if (c->len <= 0) { c->len = 0; return 0; }
	}
	int k = c->len - c->pos < n ? c->len - c->pos : n;
	memcpy(dst, c->buf + c->pos, k);
	c->pos += k;
	return k;
}

// GET <path>?<query>&token=..; returns 1 with headers consumed on HTTP 200.
static int http_get(Conn *c, const char *pathq) {
	memset(c, 0, sizeof *c);
	c->fd = -1;
	struct hostent *he = gethostbyname(host);
	if (!he) return 0;
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port) };
	memcpy(&sa.sin_addr, he->h_addr_list[0], 4);
	if ((c->fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) return 0;
	if (connect(c->fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(c->fd); c->fd = -1; return 0; }
	static char req[3072];
	int n = snprintf(req, sizeof req, "GET %s&token=%s HTTP/1.0\r\nHost: %s\r\n\r\n", pathq, token, host);
	send(c->fd, req, n, 0);
	char line[256]; int li = 0, status = 0, first = 1; u8 ch;
	while (conn_read(c, &ch, 1)) {   // headers, line by line
		if (ch == '\r') continue;
		if (ch != '\n') { if (li < 255) line[li++] = ch; continue; }
		line[li] = 0;
		if (first) { sscanf(line, "HTTP/%*s %d", &status); first = 0; }
		else if (!strncasecmp(line, "X-Duration:", 11)) c->duration = atof(line + 11);
		if (li == 0) return status == 200;
		li = 0;
	}
	return 0;
}

static void conn_close(Conn *c) {
	if (c->fd >= 0) { shutdown(c->fd, SHUT_RDWR); close(c->fd); }
	c->fd = -1;
}

// ---- buffered stream: a reader thread fills a power-of-two ring from the socket ----
typedef struct {
	Conn c; u8 *ring; u32 size, low;
	volatile u32 head, tail; volatile int eof, stop, waiting;
	Thread th;
} Stream;

static u32 avail(Stream *s) { return s->head - s->tail; }

static void reader(void *arg) {
	Stream *s = arg;
	while (!s->stop) {
		u32 space = s->size - avail(s), off = s->head & (s->size - 1), k = s->size - off;
		if (space < 4096) { svcSleepThread(5000000); continue; }
		if (k > space) k = space;
		if (k > 32768) k = 32768;
		int n = recv(s->c.fd, s->ring + off, k, 0);
		if (n <= 0) break;
		__sync_synchronize();
		s->head += n;
	}
	s->eof = 1;
}

static int stream_open(Stream *s, const char *q, u32 size, u32 low) {
	memset(s, 0, sizeof *s);
	if (!http_get(&s->c, q)) { conn_close(&s->c); return 0; }
	s->size = size; s->low = low;
	s->ring = malloc(size);
	int left = s->c.len - s->c.pos;   // body bytes that came in with the headers
	memcpy(s->ring, s->c.buf + s->c.pos, left);
	s->head = left;
	s->th = threadCreate(reader, s, 16 * 1024, 0x2E, 2, false);
	if (!s->th) s->th = threadCreate(reader, s, 16 * 1024, 0x2E, -2, false);
	return 1;
}

static void stream_close(Stream *s) {
	s->stop = 1;
	conn_close(&s->c);   // unblocks recv
	if (s->th) { threadJoin(s->th, U64_MAX); threadFree(s->th); }
	free(s->ring);
	memset(s, 0, sizeof *s);
	s->c.fd = -1;
}

// Up to n bytes; blocks while empty, and after running dry waits for `low` bytes before resuming.
static int stream_read(Stream *s, void *dst, int n) {
	if (!avail(s)) {
		s->waiting = 1;
		while (!s->stop && !s->eof && avail(s) < s->low) svcSleepThread(10000000);
		s->waiting = 0;
		if (!avail(s)) return 0;
	}
	u32 a = avail(s), k = (u32)n < a ? (u32)n : a, off = s->tail & (s->size - 1), first = s->size - off;
	if (first > k) first = k;
	memcpy(dst, s->ring + off, first);
	memcpy((u8 *)dst + first, s->ring, k - first);
	__sync_synchronize();
	s->tail += k;
	return k;
}

static int stream_readn(Stream *s, void *dst, int n) {
	for (int got = 0, k; got < n; got += k)
		if ((k = stream_read(s, (u8 *)dst + got, n - got)) <= 0) return 0;
	return 1;
}

// ---- browse: /api/browse JSON, scanned for the few fields we need ----
// ponytail: not a JSON parser; each item object is cut into its own string and searched. Fine for what the server emits.
#define MAXI 512
typedef struct { char name[96], title[96], path[512], plot[400]; int dir, year; double size; } Item;
static Item items[MAXI];
static int nitems;
static char curpath[512], parentpath[512];
static char *json;

static int jstr(const char *p, const char *key, char *out, int max) {  // "key":"value"
	char pat[32]; snprintf(pat, sizeof pat, "\"%s\":\"", key);
	const char *s = strstr(p, pat);
	out[0] = 0;
	if (!s) return 0;
	s += strlen(pat);
	int i = 0;
	for (; *s && *s != '"'; s++) {
		if (*s == '\\' && s[1]) { s++; if (*s == 'n') { if (i < max - 1) out[i++] = ' '; continue; } }
		if (i < max - 1) out[i++] = *s;
	}
	out[i] = 0;
	return 1;
}

static double jnum(const char *p, const char *key) {   // "key":123 (null/missing = 0)
	char pat[32]; snprintf(pat, sizeof pat, "\"%s\":", key);
	const char *s = strstr(p, pat);
	return s ? atof(s + strlen(pat)) : 0;
}

static int browse(const char *dir) {
	static char q[2048], enc[1600];
	urlenc(enc, dir);
	snprintf(q, sizeof q, "/api/browse?path=%s", enc);
	Conn c;
	message("Loading...", dir[0] ? dir : NULL);
	if (!http_get(&c, q)) { conn_close(&c); return 0; }
	int cap = 1 << 20, len = 0, k;
	free(json); json = malloc(cap + 1);
	while (len < cap && (k = conn_read(&c, json + len, cap - len)) > 0) len += k;
	json[len] = 0;
	conn_close(&c);
	char *it0 = strstr(json, "\"items\"");
	if (it0) *it0 = 0;   // header fields only before this
	jstr(json, "currentPath", curpath, sizeof curpath);
	jstr(json, "parentPath", parentpath, sizeof parentpath);
	nitems = 0;
	char *p = it0 ? strstr(it0 + 1, "{\"name\":\"") : NULL;
	while (p && nitems < MAXI) {
		char *next = strstr(p + 1, "{\"name\":\"");
		if (next) next[-1] = 0;   // the ',' between objects
		Item *it = &items[nitems];
		jstr(p, "name", it->name, sizeof it->name);
		jstr(p, "path", it->path, sizeof it->path);
		if (!jstr(p, "cleanTitle", it->title, sizeof it->title) || !it->title[0]) strcpy(it->title, it->name);
		jstr(p, "plot", it->plot, sizeof it->plot);
		it->dir = strstr(p, "\"isDirectory\":true") != NULL;
		it->year = jnum(p, "year");
		it->size = jnum(p, "size");
		if (it->path[0] && (it->dir || strstr(p, "\"isVideo\":true"))) nitems++;
		p = next;
	}
	return 1;
}

// ---- audio: WAV IMA-ADPCM (ffmpeg adpcm_ima_wav, stereo) -> ndsp ----
#include "ima.h"

#define NWB 16
static Stream as, vs;
static volatile int playing, audio_ok, paused;
static volatile u64 samples_done;   // audio clock: frames fully played
static int rate, ndsp_ok, spb;
static const char *volatile audio_err;
static ndspWaveBuf wb[NWB];
static s16 *pcm;
static volatile int playing_wb = -1;   // for the scope

static void audio_thread(void *arg) {
	(void)arg;
	u8 hdr[12]; u8 fmt[20] = {0};
	audio_err = "no WAV header";
	if (!stream_readn(&as, hdr, 12) || memcmp(hdr, "RIFF", 4)) return;
	for (;;) {   // walk chunks to "data"
		if (!stream_readn(&as, hdr, 8)) return;
		u32 sz = hdr[4] | hdr[5] << 8 | hdr[6] << 16 | (u32)hdr[7] << 24;
		if (!memcmp(hdr, "data", 4)) break;
		for (u32 i = 0; i < sz; i++) { u8 x; if (!stream_readn(&as, &x, 1)) return; if (i < 20 && !memcmp(hdr, "fmt ", 4)) fmt[i] = x; }   // only the fmt chunk; LIST etc. follow it
		if (sz & 1) { u8 x; stream_readn(&as, &x, 1); }
	}
	rate = fmt[4] | fmt[5] << 8 | fmt[6] << 16;
	int align = fmt[12] | fmt[13] << 8;
	audio_err = "bad WAV format";
	if ((fmt[0] | fmt[1] << 8) != 0x11 || fmt[2] != 2 || align < 16 || align > 4096) return;
	audio_err = ndsp_ok ? NULL : "ndspInit failed (dspfirm.cdc?)";
	spb = (align - 8) + 1;   // stereo: (align - 4*2) * 8 / (4*2) + 1

	ndspChnReset(0);
	ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
	ndspChnSetRate(0, rate);
	ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
	float mix[12] = {1.0f, 1.0f};
	ndspChnSetMix(0, mix);
	memset(wb, 0, sizeof wb);
	pcm = linearAlloc(NWB * spb * 4);
	u8 *blk = malloc(align);
	audio_ok = 1;
	int next = 0, queued = 0;
	while (playing) {
		while (queued && wb[(next - queued + NWB) % NWB].status == NDSP_WBUF_DONE) { samples_done += spb; queued--; }
		playing_wb = queued ? (next - queued + NWB) % NWB : -1;
		if (queued == NWB) { svcSleepThread(5000000); continue; }   // ring full
		if (!stream_readn(&as, blk, align)) break;
		s16 *o = pcm + next * spb * 2;
		ima_block(blk, align, o);
		DSP_FlushDataCache(o, spb * 4);
		wb[next].data_vaddr = o; wb[next].nsamples = spb; wb[next].status = NDSP_WBUF_FREE;
		ndspChnWaveBufAdd(0, &wb[next]);
		queued++; next = (next + 1) % NWB;
	}
	while (playing && queued) {   // EOF: let the tail play out, keep the clock moving
		if (wb[(next - queued + NWB) % NWB].status == NDSP_WBUF_DONE) { samples_done += spb; queued--; } else svcSleepThread(5000000);
	}
	ndspChnWaveBufClear(0);
	audio_ok = 0; playing_wb = -1;
	linearFree(pcm); pcm = NULL; free(blk);
}

// ---- player UI (bottom screen) ----
typedef struct { const Item *it; int start, now; float dur; int buffering, pct; } PlayerView;

static float buffered_s(void) {
	float v = vs.ring ? avail(&vs) / (float)VBPS : 0, a = as.ring ? avail(&as) / (float)ABPS : v;
	return v < a ? v : a;
}

static void draw_player(PlayerView *v, int tick) {
	Canvas c = canvas(GFX_BOTTOM);
	rect(&c, 0, 0, 320, 240, C_BG);
	header(&c, v->buffering ? "BUFFERING" : paused ? "PAUSED" : "PLAYING");

	// title, marquee when it doesn't fit
	const char *t = v->it->title;
	int tw = tlen(t, 2);
	rect(&c, 0, 28, 320, 18, C_BG);
	if (tw <= 300) text(&c, 10, 30, t, C_TXT, 2, 310);
	else {
		int span = tw + 40, off = (tick * 2) % span;
		text(&c, 10 - off, 30, t, C_TXT, 2, 330);
		text(&c, 10 - off + span, 30, t, C_TXT, 2, 330);
		rect(&c, 0, 28, 10, 18, C_BG); rect(&c, 310, 28, 10, 18, C_BG);
	}
	char sub[64];
	if (v->it->year) snprintf(sub, sizeof sub, "%d  -  %s", v->it->year, v->it->name);
	else snprintf(sub, sizeof sub, "%s", v->it->name);
	text(&c, 10, 52, sub, C_DIM, 1, 310);

	// scope
	rect(&c, 10, 68, 300, 70, 0x000000);
	rect(&c, 10, 103, 300, 1, 0x0d2a18);
	int w = playing_wb;
	if (w >= 0 && pcm && spb && !paused) {
		const s16 *s = pcm + w * spb * 2;
		int prev = 103;
		for (int x = 0; x < 300; x++) {
			int i = x * (spb - 1) / 299;
			int y = 103 - ((s[i * 2] + s[i * 2 + 1]) >> 1) * 32 / 32768;
			int a = prev < y ? prev : y, b = prev < y ? y : prev;
			rect(&c, 10 + x, a, 1, b - a + 1, C_SCOPE);
			prev = y;
		}
	} else if (v->buffering) {
		char b[32]; snprintf(b, sizeof b, "buffering %d%%", v->pct);
		text(&c, 160 - tlen(b, 1) / 2, 100, b, C_DIM, 1, 310);
	}

	// seek bar: played, buffered ahead
	int bx = 10, bw = 300, by = 152;
	rect(&c, bx, by, bw, 6, C_LINE);
	if (v->dur > 0) {
		int p = bw * v->now / v->dur, b = bw * (v->now + buffered_s()) / v->dur;
		if (p > bw) p = bw;
		if (b > bw) b = bw;
		rect(&c, bx + p, by, b - p, 6, 0x4a5560);
		rect(&c, bx, by, p, 6, C_ACC);
		rect(&c, bx + p - 2, by - 3, 4, 12, C_TXT);
	}
	char a[16], d[16], r[48];
	fmt_time(a, v->now); fmt_time(d, (int)v->dur);
	text(&c, 10, 166, a, C_TXT, 1, 320);
	if (v->dur > 0) text(&c, 310 - tlen(d, 1), 166, d, C_DIM, 1, 320);
	snprintf(r, sizeof r, "buf %.1fs%s%s", buffered_s(), audio_ok ? "" : "  ", audio_ok ? "" : audio_err ? audio_err : "no audio");
	text(&c, 160 - tlen(r, 1) / 2, 166, r, C_DIM, 1, 320);

	// transport
	const char *btn[4] = {"L -30", paused ? "A play" : "A pause", "B stop", "R +30"};
	for (int i = 0; i < 4; i++) {
		int x = 10 + i * 76;
		rect(&c, x, 190, 72, 28, C_PANEL);
		rect(&c, x, 190, 72, 1, C_LINE);
		text(&c, x + 36 - tlen(btn[i], 1) / 2, 200, btn[i], i == 1 ? C_ACC : C_TXT, 1, x + 72);
	}
	text(&c, 10, 228, "touch the bar to seek", 0x4a5560, 1, 320);
}

// ---- video: Annex B NAL splitter -> MVD -> top framebuffer ----
static u8 *nalbuf;            // linear memory, MVD DMA reads it
#define VBUF (512 * 1024)
static u8 vbuf[VBUF];

static int find_sc(const u8 *b, int from, int len) {   // index of next 00 00 01
	for (int i = from; i + 2 < len; i++)
		if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) return i;
	return -1;
}

// MVD writes the top framebuffer by DMA, so only the CPU-drawn bottom one needs a cache flush.
static void flush_bottom(void) { GSPGPU_FlushDataCache(gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL), 320 * 240 * 3); }

static void clear_top(void) {
	for (int i = 0; i < 2; i++) {
		memset(gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL), 0, 240 * 400 * 2);
		gfxSwapBuffers(); gspWaitForVBlank();
	}
}

// Returns 0 to go back to the list, -1 to quit the app.
static int play(const Item *it) {
	static char q[2048], enc[1600];
	int start = 0, result = 0;
	urlenc(enc, it->path);
	for (;;) {
		PlayerView v = { it, start, start, 0, 1, 0 };
		snprintf(q, sizeof q, "/api/video-transcode?profile=3ds&track=v&start=%d&path=%s", start, enc);
		if (!stream_open(&vs, q, 4 << 20, VBPS * REBUF_S)) { message("Video request failed.", it->name); svcSleepThread(2000000000LL); return 0; }
		v.dur = vs.c.duration;
		snprintf(q, sizeof q, "/api/video-transcode?profile=3ds&track=a&start=%d&path=%s", start, enc);
		int have_audio = stream_open(&as, q, 2 << 20, ABPS * REBUF_S);
		playing = 1; samples_done = 0; audio_ok = 0; paused = 0;
		audio_err = have_audio ? "audio starting" : "audio request failed";

		// prebuffer
		int tick = 0;
		while (aptMainLoop()) {
			hidScanInput();
			if (hidKeysDown() & KEY_B) { result = 0; goto stop; }
			u32 vneed = VBPS * PRE_S, aneed = ABPS * PRE_S;
			int vp = vs.eof ? 100 : avail(&vs) * 100 / vneed, ap = !have_audio || as.eof ? 100 : avail(&as) * 100 / aneed;
			v.pct = vp < ap ? vp : ap;
			if (v.pct >= 100) break;
			draw_player(&v, tick++);
			flush_bottom(); gfxSwapBuffers(); gspWaitForVBlank();
		}
		v.buffering = 0;
		Thread at = have_audio ? threadCreate(audio_thread, NULL, 64 * 1024, 0x2F, 2, false) : NULL;
		if (!at && have_audio) at = threadCreate(audio_thread, NULL, 64 * 1024, 0x2F, -2, false);

		MVDSTD_Config cfg;
		Result r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, MVD_DEFAULT_WORKBUF_SIZE, NULL);
		if (R_FAILED(r)) { message("MVD init failed. New 3DS / New 2DS XL only.", NULL); svcSleepThread(3000000000LL); result = 0; goto join; }
		mvdstdGenerateDefaultConfig(&cfg, 240, 400, 240, 400, NULL, NULL, NULL);

		int frames = 0, len = 0;
		u8 *lastfb = NULL;
		u64 sys_ms = 0, last = osGetTime();   // system clock (no audio), minus pauses
		result = 0;
		while (aptMainLoop()) {
			hidScanInput();
			u32 k = hidKeysDown();
			v.now = start + frames / FPS;
			if (k & KEY_START) { result = -1; break; }
			if (k & KEY_B) { result = 0; break; }
			if (k & KEY_A) { paused = !paused; if (audio_ok) ndspChnSetPaused(0, paused); }
			int seek_to = -1;
			if (k & (KEY_L | KEY_DLEFT)) seek_to = v.now - SEEK;
			if (k & (KEY_R | KEY_DRIGHT)) seek_to = v.now + SEEK;
			if ((k & KEY_TOUCH) && v.dur > 0) {
				touchPosition tp; hidTouchRead(&tp);
				if (tp.py >= 140 && tp.py <= 170) seek_to = (tp.px - 10) * v.dur / 300;
				else if (tp.py >= 190 && tp.py < 218) {   // transport buttons
					int b = (tp.px - 10) / 76;
					if (b == 0) seek_to = v.now - SEEK;
					if (b == 1) { paused = !paused; if (audio_ok) ndspChnSetPaused(0, paused); }
					if (b == 2) { result = 0; break; }
					if (b == 3) seek_to = v.now + SEEK;
				}
			}
			if (seek_to >= 0 || (k & (KEY_L | KEY_DLEFT))) {
				start = seek_to < 0 ? 0 : seek_to;
				if (v.dur > 0 && start > v.dur - 1) start = v.dur - 1;
				result = 1; break;
			}

			u64 t = osGetTime();
			if (!paused && !vs.waiting) sys_ms += t - last;
			last = t;
			v.buffering = vs.waiting || as.waiting;

			if (paused) {   // keep the last frame on top: copy it into the buffer we're about to show
				draw_player(&v, frames);
				u8 *back = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
				if (lastfb && back != lastfb) { memcpy(back, lastfb, 240 * 400 * 2); GSPGPU_FlushDataCache(back, 240 * 400 * 2); }
				flush_bottom(); gfxSwapBuffers(); gspWaitForVBlank();
				if (lastfb) lastfb = back;
				continue;
			}

			// next NAL: [s, e) where both start with 00 00 01
			int s = find_sc(vbuf, 0, len), e = s < 0 ? -1 : find_sc(vbuf, s + 3, len);
			if (e < 0) {
				if (vs.eof && !avail(&vs)) { if (len > 3 && s >= 0) e = len; else break; }
				else {
					if (s > 0) { memmove(vbuf, vbuf + s, len - s); len -= s; }
					if (len == VBUF) len = 0;   // NAL bigger than the buffer: drop it
					int n = stream_read(&vs, vbuf + len, VBUF - len > 65536 ? 65536 : VBUF - len);
					if (n > 0) len += n;
					continue;
				}
			}
			int ee = (e < len && e > s && vbuf[e - 1] == 0) ? e - 1 : e;   // trailing zero belongs to a 4-byte start code
			int n = ee - s;
			memcpy(nalbuf, vbuf + s, n);
			GSPGPU_FlushDataCache(nalbuf, n);
			memmove(vbuf, vbuf + e, len - e); len -= e;
			r = mvdstdProcessVideoFrame(nalbuf, n, 0, NULL);
			if (!MVD_CHECKNALUPROC_SUCCESS(r)) continue;   // a bad NAL: skip it, the next IDR recovers
			if (r == MVD_STATUS_PARAMSET || r == MVD_STATUS_INCOMPLETEPROCESSING) continue;

			// pace: show frame n when the clock reaches n/FPS (audio clock if we have sound)
			// ponytail: no frame dropping; a late frame just shows late and the clock catches it up.
			for (;;) {
				u64 ms = audio_ok && rate ? samples_done * 1000 / rate : sys_ms + (osGetTime() - last);
				if (ms * FPS >= (u64)frames * 1000 || !aptMainLoop()) break;
				svcSleepThread(2000000);
			}
			draw_player(&v, frames);
			lastfb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
			cfg.physaddr_outdata0 = osConvertVirtToPhys(lastfb);
			mvdstdRenderVideoFrame(&cfg, true);
			flush_bottom();
			gfxSwapBuffersGpu();
			gspWaitForVBlank();   // the swap lands at vblank; drawing the next frame before then hits the shown buffer (flashes)
			frames++;
		}
		mvdstdExit();
	join:
		playing = 0;
		stream_close(&vs); stream_close(&as);   // also unblocks the audio thread
		if (at) { threadJoin(at, U64_MAX); threadFree(at); }
		clear_top();
		if (result != 1) return result;   // 1 = seek: loop and reopen at the new start
		continue;
	stop:
		playing = 0;
		stream_close(&vs); stream_close(&as);
		return result;
	}
}

// ---- list UI: list on the bottom, details of the selection on top ----
#define ROWS 10
#define ROWH 20

static void icon(Canvas *c, int x, int y, int dir, u32 col) {
	if (dir) { rect(c, x, y + 1, 5, 2, col); rect(c, x, y + 3, 11, 8, col); }
	else for (int i = 0; i < 6; i++) rect(c, x + 2 + i, y + 1 + i, 1, 11 - 2 * i, col);   // play triangle
}

static void draw_list(int sel, int top) {
	Canvas c = canvas(GFX_BOTTOM);
	rect(&c, 0, 0, 320, 240, C_BG);
	const char *crumb = strrchr(curpath, '/'), *bs = strrchr(curpath, '\\');   // server may run on Windows
	if (bs > crumb) crumb = bs;
	header(&c, crumb && crumb[1] ? crumb + 1 : "Library");
	for (int i = top; i < nitems && i < top + ROWS; i++) {
		int y = 24 + (i - top) * ROWH;
		Item *it = &items[i];
		if (i == sel) rect(&c, 0, y, 314, ROWH - 1, 0x3a2622), rect(&c, 0, y, 3, ROWH - 1, C_ACC);
		icon(&c, 8, y + 3, it->dir, it->dir ? 0xe8b25a : (i == sel ? C_ACC : C_DIM));
		char right[16] = "";
		if (it->year) snprintf(right, sizeof right, "%d", it->year);
		else if (!it->dir && it->size) snprintf(right, sizeof right, "%.0fM", it->size / 1048576);
		int rx = 308 - tlen(right, 1);
		text(&c, 26, y + 6, it->title, i == sel ? C_TXT : 0xc0c6cc, 1, rx - 6);
		text(&c, rx, y + 6, right, C_DIM, 1, 320);
	}
	if (!nitems) text(&c, 120, 110, "(empty)", C_DIM, 1, 320);
	if (nitems > ROWS) {   // scrollbar
		int h = 200 * ROWS / nitems, y = 24 + (200 - h) * top / (nitems - ROWS);
		rect(&c, 316, 24, 3, 200, C_PANEL); rect(&c, 316, y, 3, h, C_DIM);
	}
	rect(&c, 0, 224, 320, 16, C_PANEL);
	text(&c, 6, 228, "A open  B back  L/R page  START quit", C_DIM, 1, 320);

	// top: details
	Canvas t = canvas(GFX_TOP);
	rect(&t, 0, 0, 400, 240, C_BG);
	header(&t, curpath);
	if (nitems) {
		Item *it = &items[sel];
		icon(&t, 16, 40, it->dir, it->dir ? 0xe8b25a : C_ACC);
		int y = 34;
		char line[48]; const char *s = it->title;
		for (int n = 0; *s && n < 2; n++, y += 20) {   // title, up to two lines at 2x
			int k = strlen(s) > 22 ? 22 : strlen(s);
			if (k < (int)strlen(s)) { int sp = k; while (sp > 0 && s[sp] != ' ') sp--; if (sp > 0) k = sp; }
			snprintf(line, sizeof line, "%.*s", k, s);
			text(&t, 40, y, line, C_TXT, 2, 396);
			s += k; while (*s == ' ') s++;
		}
		char meta[80] = "";
		if (it->dir) snprintf(meta, sizeof meta, "Folder");
		else if (it->year) snprintf(meta, sizeof meta, "%d  |  %.1f MB", it->year, it->size / 1048576);
		else snprintf(meta, sizeof meta, "%.1f MB", it->size / 1048576);
		text(&t, 40, y + 4, meta, C_ACC, 1, 396);
		y += 22;
		rect(&t, 16, y, 368, 1, C_LINE);
		if (it->plot[0]) y = wrap(&t, 16, y + 10, 368, it->plot, 0xc0c6cc, 10);
		text(&t, 16, 222, it->name, 0x4a5560, 1, 396);
	}
	gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
}

static void load_cfg(void) {
	FILE *f = fopen("sdmc:/3ds/nedflix.cfg", "r");
	char line[256];
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "server=", 7)) {
			snprintf(host, sizeof host, "%s", line + 7);
			char *c = strchr(host, ':');
			if (c) { *c = 0; port = atoi(c + 1); }
		} else if (!strncmp(line, "token=", 6)) snprintf(token, sizeof token, "%s", line + 6);
	}
	fclose(f);
}

static void wait_quit(void) {
	while (aptMainLoop()) { gspWaitForVBlank(); hidScanInput(); if (hidKeysDown() & KEY_START) break; }
}

// Started by BENTO (or anything else) with a .3dsx as argv[1]: that program starts again when we quit, through
// Luma3DS's homebrew loader, the way BENTO launches us.
static Result hbldr_buf(Handle h, u32 cmd, const void *buf, u32 size) {
	u32 *c = getThreadCommandBuffer();
	c[0] = IPC_MakeHeader(cmd, 0, 2);
	c[1] = IPC_Desc_StaticBuffer(size, cmd == 2 ? 0 : 1);
	c[2] = (u32)buf;
	Result r = svcSendSyncRequest(h);
	return R_SUCCEEDED(r) ? (Result)c[1] : r;
}

static void go_back(const char *path) {
	Handle h;
	if (R_FAILED(svcConnectToPort(&h, "hb:ldr"))) return;
	static u32 av[0x400 / 4];
	av[0] = 1;
	snprintf((char *)&av[1], sizeof av - 4, "%s", path);
	const char *target = strncmp(path, "sdmc:", 5) ? path : path + 5;
	Result r = hbldr_buf(h, 2, target, strlen(target) + 1);
	if (R_SUCCEEDED(r)) r = hbldr_buf(h, 3, av, sizeof av);
	svcCloseHandle(h);
	if (R_SUCCEEDED(r)) aptSetChainloaderToSelf();
}

int main(int argc, char **argv) {
	osSetSpeedupEnable(true);
	gfxInit(GSP_RGB565_OES, GSP_BGR8_OES, false);
	font = consoleGetDefault()->font.gfx;
	hidSetRepeatParameters(18, 4);
	load_cfg();
	u32 *socmem = memalign(0x1000, 0x100000);
	if (!socmem || R_FAILED(socInit(socmem, 0x100000))) { message("socInit failed.", "START to quit"); wait_quit(); goto out; }
	ndsp_ok = R_SUCCEEDED(ndspInit());   // missing dspfirm.cdc = no sound, video still plays
	nalbuf = linearMemAlign(VBUF, 0x40);
	clear_top();

	if (!*token) { message("No config.", "Create sdmc:/3ds/nedflix.cfg with server=<ip>:3000 and token=<LAN_TOKEN>.  START to quit"); wait_quit(); goto out; }
	if (!browse("")) { message("Can't reach Nedflix.", "Check server= and token= in sdmc:/3ds/nedflix.cfg.  START to quit"); wait_quit(); goto out; }

	int sel = 0, top = 0, redraw = 1;
	while (aptMainLoop()) {
		hidScanInput();
		u32 k = hidKeysDownRepeat(), kd = hidKeysDown();
		if (kd & KEY_START) break;
		int open = 0;
		if ((k & KEY_DOWN) && sel < nitems - 1) sel++, redraw = 1;
		if ((k & KEY_UP) && sel > 0) sel--, redraw = 1;
		if (k & (KEY_R | KEY_RIGHT)) sel = sel + ROWS < nitems ? sel + ROWS : (nitems ? nitems - 1 : 0), redraw = 1;
		if (k & (KEY_L | KEY_LEFT)) sel = sel > ROWS ? sel - ROWS : 0, redraw = 1;
		if (kd & KEY_TOUCH) {
			touchPosition tp; hidTouchRead(&tp);
			int row = top + (tp.py - 24) / ROWH;
			if (tp.py >= 24 && tp.py < 24 + ROWS * ROWH && row < nitems) { if (row == sel) open = 1; else sel = row, redraw = 1; }
			if (tp.py < 22 && strcmp(curpath, parentpath)) kd |= KEY_B;   // tap the header: up a folder
		}
		if ((kd & KEY_B) && strcmp(curpath, parentpath)) {
			static char up[512]; strcpy(up, parentpath);
			if (browse(up)) sel = top = 0;
			redraw = 1;
		}
		if (((kd & KEY_A) || open) && nitems) {
			Item *it = &items[sel];
			if (it->dir) { static char d[512]; strcpy(d, it->path); if (browse(d)) sel = top = 0; }
			else if (play(it) < 0) break;
			redraw = 1;
		}
		if (redraw) {
			if (sel < top) top = sel;
			if (sel >= top + ROWS) top = sel - ROWS + 1;
			draw_list(sel, top);
			redraw = 0;
		} else gspWaitForVBlank();
	}
out:
	ndspExit();
	socExit();
	gfxExit();
	if (argc > 1 && strstr(argv[1], ".3dsx")) go_back(argv[1]);
	return 0;
}
