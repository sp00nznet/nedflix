// Host check: our IMA decoder must match ffmpeg's decode bit for bit.
//   ffmpeg -i x.mp4 -c:a adpcm_ima_wav -ar 24000 -ac 2 a.wav && ffmpeg -i a.wav -f s16le ref.raw
//   cc tools/ima_check.c -o ima_check && ./ima_check a.wav ref.raw
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
typedef int16_t s16; typedef uint8_t u8;
#include "../source/ima.h"
int main(int c, char **v) {
	FILE *a = fopen(v[1], "rb"), *r = fopen(v[2], "rb");
	u8 h[4096]; int n = fread(h, 1, 4096, a); u8 *d = h; while (d + 4 < h + n && memcmp(d, "data", 4)) d++;
	int align = h[32] | h[33] << 8, spb = align - 7; fseek(a, d - h + 8, SEEK_SET);
	u8 *blk = malloc(align); s16 *o = malloc(spb * 4), *ref = malloc(spb * 4); long blocks = 0, bad = 0;
	while (fread(blk, 1, align, a) == (size_t)align && fread(ref, 4, spb, r) == (size_t)spb) {
		ima_block(blk, align, o); bad += memcmp(o, ref, spb * 4) != 0; blocks++;
	}
	printf("%ld blocks, %ld mismatched\n", blocks, bad); return bad || !blocks;
}
