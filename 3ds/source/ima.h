// IMA-ADPCM (ffmpeg adpcm_ima_wav, stereo) block decoder. Checked by tools/ima_check.c.
#pragma once
static const int ima_step[89] = {7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
static const int ima_idx[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};

static s16 ima_nib(int *pred, int *idx, int n) {
	int st = ima_step[*idx], d = st >> 3;
	if (n & 1) d += st >> 2;
	if (n & 2) d += st >> 1;
	if (n & 4) d += st;
	*pred += (n & 8) ? -d : d;
	if (*pred > 32767) *pred = 32767; else if (*pred < -32768) *pred = -32768;
	*idx += ima_idx[n];
	if (*idx < 0) *idx = 0; else if (*idx > 88) *idx = 88;
	return *pred;
}

// One block of block_align bytes, 2 channels -> spb interleaved stereo frames.
static void ima_block(const u8 *b, int align, s16 *out) {
	int pred[2], idx[2];
	for (int ch = 0; ch < 2; ch++) {
		pred[ch] = (s16)(b[ch * 4] | b[ch * 4 + 1] << 8);
		idx[ch] = b[ch * 4 + 2] > 88 ? 88 : b[ch * 4 + 2];
		out[ch] = pred[ch];
	}
	int f = 1;
	for (const u8 *p = b + 8; p + 8 <= b + align; p += 8, f += 8)   // 4 bytes ch0, 4 bytes ch1 = 8 frames
		for (int ch = 0; ch < 2; ch++)
			for (int i = 0; i < 4; i++) {
				out[(f + i * 2) * 2 + ch] = ima_nib(&pred[ch], &idx[ch], p[ch * 4 + i] & 15);
				out[(f + i * 2 + 1) * 2 + ch] = ima_nib(&pred[ch], &idx[ch], p[ch * 4 + i] >> 4);
			}
}

