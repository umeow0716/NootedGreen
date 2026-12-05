#pragma once
// H.264 VDEnc encode: the ICL VA driver's (CodechalVdencAvcStateG11) Gen11
// batch rebuilt as Gen12 before submission, with its generic 0x82 relocation
// record remapped to the moved dwords. Checked command by command against the
// Gen12 batch the TGL driver path produces for the same stream (vdenc_gen12.hpp,
// which encodes correctly): the same commands in the same order, except that
// this driver keeps MFX_AVC_IMG_STATE and VDENC_IMG_STATE in a second-level
// batch (patched where they are written, nyva.cpp). Gen12 grows
// VDENC_PIPE_MODE_SELECT (2 -> 6), VDENC_PIPE_BUF_ADDR_STATE (62 -> 71) and
// VDENC_WALKER_STATE (10 -> 27) and shrinks VDENC_WEIGHTSOFFSETS_STATE (5 -> 3).
// This driver keeps every row store in the internal cache (it allocates no
// row-store buffers): the Gen12 offsets are mhw_vdbox_mfx_g12_X.cpp's and
// mhw_vdbox_vdenc_g12_X.h's (64-byte units, frame pictures up to 4096 wide).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace NyvaAvcEnc {

// Bring-up experiments (bits): 2 slice DW6/DW9 as the Gen12 path,
// 4 VDENC_PIPE_MODE_SELECT DW1 as the Gen12 path.
inline uint32_t experiment;

struct Output {
	uint32_t batch[1536];
	size_t words = 0;
	uint32_t relocs[1024];
	size_t relocWords = 0;
	const char *reason = "input";
};

namespace detail {
inline uint32_t commandLength(uint32_t h) {
	switch (h >> 29) {
	case 0: {
		const uint32_t op = h >> 23 & 0x3f;
		if (op == 0x20) return (h & 0x3ff) + 2;
		if (op == 0x26) return (h & 0x3f) + 2;
		if (op == 0x22 || op == 0x24 || op == 0x29 || op == 0x2a || op == 0x2e || op == 0x31 || op == 0x1d || op == 0x36) return (h & 0xff) + 2;
		return 1;
	}
	case 3: return h >> 16 == 0x6800 ? 1 : (h & 0xfff) + 2;
	default: return 0;
	}
}
// Memory attributes as the Gen12 path sets them; the row-store cache select bit stays.
inline uint32_t mocs(uint32_t v) { return v & 0x1000 ? 0x1000 : 6; }
constexpr uint32_t bsdMpc = 0, mpr = 256, intra = 512, vlf = 768, vdenc = 1280;
} // namespace detail

// in: the batch (MI_BATCH_BUFFER_END included); record: the 0x82 record,
// length dwords (header included). Entries (5 dwords from record[3] while bit 0
// is set) carry their batch dword offset in bits 5..24.
inline bool convert(const uint32_t *in, size_t words, const uint32_t *record, size_t length, Output &o) {
	using namespace detail;
	o.words = o.relocWords = 0;
	if (words < 16 || words > 1400 || in[0] != 0x13000082 || in[4] || in[5] != 0x10000002 || length < 8 || length > 1024) {
		o.reason = "prologue";
		return false;
	}
	uint32_t width = 0, nextSlice = 0;
	for (size_t i = 10; i < words;) {
		const uint32_t h = in[i], n = commandLength(h);
		if (!n || i + n > words) { o.reason = "parse"; return false; }
		if (h == 0x70810004) width = (in[i + 2] >> 4 & 0x3fff) + 1;
		if (h == 0x71030009) nextSlice = in[i + 5];
		if (h >> 23 == 0x0a) break;
		i += n;
	}
	if (!width || width > 4096) { o.reason = "geometry"; return false; }

	static uint32_t map[1536]; // callers serialize
	struct Extra { uint32_t from, to; };
	Extra extra[16];
	uint32_t extras = 0;
	uint32_t *out = o.batch;
	size_t w = 0;
	constexpr size_t cap = sizeof(o.batch) / 4;
	auto put = [&](uint32_t v) { if (w < cap) out[w] = v; w++; };

	// Prologue as the HEVC encoder's: MI_FORCE_WAKEUP (MFX well), the status
	// MI_STORE_DATA_IMM moved to dword 2, dword 6 free for the kext's marker.
	for (size_t i = 0; i < 10; i++) map[i] = ~0U;
	const uint32_t prologue[10] = {0x0e800000, 0x03000200, 0x10000002, in[6], in[7], in[8], 0, 0, 0, 0};
	for (uint32_t v : prologue) put(v);
	map[6] = 3, map[7] = 4, map[8] = 5;

	bool pipeMode = false, mfxBuffers = false, vdencBuffers = false, walker = false, end = false;
	size_t modeOut = 0, pbaOut = 0;
	for (size_t i = 10; i < words;) {
		const uint32_t h = in[i], n = commandLength(h);
		const size_t at = w;
		for (uint32_t k = 0; k < n; k++) map[i + k] = static_cast<uint32_t>(at + k);
		auto copy = [&]() { for (uint32_t k = 0; k < n; k++) put(in[i + k]); };
		auto zeros = [&](uint32_t count) { for (uint32_t k = 0; k < count; k++) put(0); };
		auto cr = [&](uint32_t dw) { // a surface's Cr row offset as its Cb one (the next dword)
			if (extras < 16) extra[extras++] = {static_cast<uint32_t>(i + dw), static_cast<uint32_t>(at + dw + 1)};
		};
		if (h >> 29 == 0) {
			copy();
			if ((h >> 23 & 0x3f) == 0x0a) { end = true; break; }
		} else switch (h) {
		case 0x70000003: // MFX_PIPE_MODE_SELECT: no extended stream-out
			copy();
			out[at + 1] &= ~(1U << 18);
			break;
		case 0x70010004: // MFX_SURFACE_STATE
		case 0x70810004: // VDENC_SRC_SURFACE_STATE
		case 0x70820004: // VDENC_REF_SURFACE_STATE
		case 0x70830008: // VDENC_DS_REF_SURFACE_STATE
			copy();
			cr(4);
			break;
		case 0x70020042: { // MFX_PIPE_BUF_ADDR_STATE: row stores in the Gen12 cache layout
			copy();
			static const uint8_t attributes[] = {3, 6, 9, 12, 15, 18, 51, 54, 57, 60, 64, 67};
			for (uint32_t k : attributes) out[at + k] = mocs(out[at + k]);
			out[at + 13] = intra << 6, out[at + 14] = 0, out[at + 15] = 0x1000;
			out[at + 16] = vlf << 6, out[at + 17] = 0, out[at + 18] = 0x1000;
			mfxBuffers = true;
			break;
		}
		case 0x70030018: { // MFX_IND_OBJ_BASE_ADDR_STATE
			copy();
			static const uint8_t attributes[] = {3, 8, 13, 18, 23};
			for (uint32_t k : attributes) out[at + k] = mocs(out[at + k]);
			break;
		}
		case 0x70040008: // MFX_BSP_BUF_BASE_ADDR_STATE: BSD/MPC and MPR row stores in the cache
			// (the driver leaves the MPR one at address 0, uncached)
			copy();
			out[at + 9] = mocs(out[at + 9]);
			out[at + 1] = bsdMpc << 6, out[at + 2] = 0, out[at + 3] = 0x1000;
			out[at + 4] = mpr << 6, out[at + 5] = 0, out[at + 6] = 0x1000;
			break;
		case 0x70800000: // VDENC_PIPE_MODE_SELECT 2 -> 6, prefetch as the Gen12 path;
			// no frame statistics stream-out (the Gen12 path has it off)
			put(0x70800004), put(experiment & 4 ? 0x82 : in[i + 1] & ~(1U << 5)), put(0x002b030a), put(0x07000303), put(0), put(0);
			pipeMode = true, modeOut = at;
			break;
		case 0x71030009: // MFX_AVC_SLICE_STATE
			copy();
			if (experiment & 2) out[at + 6] = (out[at + 6] & ~0xf0f01000U) | 0x60401000U, out[at + 9] &= ~0x70000000U;
			break;
		case 0x7084003c: // VDENC_PIPE_BUF_ADDR_STATE 62 -> 71
			copy();
			out[at] = 0x70840045;
			pbaOut = at;
			for (uint32_t k = 3; k <= 60; k += 3) out[at + k] = mocs(out[at + k]);
			if (in[i + 18] & 0x1000) out[at + 16] = vdenc << 6, out[at + 17] = 0;
			out[at + 61] = 0;
			zeros(9); // tile row store, cumulative CU count, palette stream-out (HEVC only)
			vdencBuffers = true;
			break;
		case 0x70880003: // VDENC_WEIGHTSOFFSETS_STATE 5 -> 3 (the AVC dwords)
			put(0x70880001), put(in[i + 1]), put(in[i + 2]);
			map[i + 3] = map[i + 4] = ~0U;
			break;
		case 0x70870008: // VDENC_WALKER_STATE 10 -> 27
			copy();
			out[at] = 0x70870019;
			// Next slice start (MFX_AVC_SLICE_STATE DW5: X bits 0-7, Y bits 16-24).
			out[at + 2] = (nextSlice >> 16 & 0x1ff) | (nextSlice & 0xff) << 16;
			zeros(4), put(0x3f400000), put(0), put(0x003f3f3f), zeros(10);
			walker = true;
			break;
		default:
			if (h >> 29 != 3) { o.reason = "command"; return false; }
			copy();
		}
		i += n;
	}
	if (!end || !pipeMode || !mfxBuffers || !vdencBuffers || !walker || w > cap) { o.reason = "frame"; return false; }
	o.words = w;

	uint32_t *r = o.relocs;
	size_t entries = 0;
	constexpr size_t maxEntries = (sizeof(o.relocs) / 4 - 3) / 5;
	auto emit = [&](const uint32_t *e, uint32_t to) {
		if (3 + (entries + 1) * 5 > length || entries >= maxEntries) return false;
		uint32_t *d = r + 3 + entries++ * 5;
		memcpy(d, e, 20);
		d[0] = (d[0] & ~(0xfffffU << 5)) | to << 5;
		return true;
	};
	// MFX_PIPE_BUF_ADDR_STATE references (DW19..50) stay unbound, as on the
	// Gen12 path: with VDEnc the PAK takes its reference pixels from VDEnc
	// (FwdRef0..), and any bound slot faulted on Gen12 (memory CAT, I and P).
	size_t mfxPba = 0, bsp = 0;
	for (size_t a = 10; a < words; a += commandLength(in[a]) ? commandLength(in[a]) : 1) {
		if (in[a] == 0x70020042 && !mfxPba) mfxPba = a;
		if (in[a] == 0x70040008 && !bsp) bsp = a;
	}
	for (size_t k = 3; k + 5 <= length && record[k] & 1; k += 5) {
		const uint32_t *e = record + k, from = e[0] >> 5 & 0xfffff;
		if (mfxPba && from >= mfxPba + 19 && from <= mfxPba + 49) {
			out[map[from]] = 0, out[map[from] + 1] = 0;
			continue;
		}
		// Row stores this converter puts in the cache (MFX intra and
		// deblocking, BSD/MPC and MPR): the driver's own buffers, which it
		// allocates for some picture sizes (2560 wide: the deblocking one), are
		// not bound; their relocations would write a memory address over the
		// cache offset.
		if ((mfxPba && (from == mfxPba + 13 || from == mfxPba + 16)) || (bsp && (from == bsp + 1 || from == bsp + 4)))
			continue;
		if (from >= words || map[from] == ~0U || !emit(e, map[from])) { o.reason = "relocation"; return false; }
		// The 4x downscaled reconstruction: this driver has the MFX write it
		// (MFX_PIPE_BUF_ADDR_STATE DW62) and the next frame's VDEnc read it as
		// DsFwdRef0/1. On Gen12 VDEnc writes it (VDENC_PIPE_BUF_ADDR_STATE DW52).
		if (mfxPba && from == mfxPba + 62 && pbaOut && !emit(e, static_cast<uint32_t>(pbaOut + 52))) { o.reason = "relocation"; return false; }
		for (uint32_t x = 0; x < extras; x++)
			if (extra[x].from == from && !emit(e, extra[x].to)) { o.reason = "relocation"; return false; }
	}
	// VDEnc writes the 8x/4x downscaled reconstruction (VDENC_PIPE_BUF_ADDR_STATE
	// DW49, DW52) unless VDENC_PIPE_MODE_SELECT DW1 bits 10/11 disable it; this
	// driver gives it no buffers there, and the writes went to address 0 (CAT).
	bool ds8 = false, ds4 = false;
	for (size_t k = 0; k < entries; k++) {
		const uint32_t to = r[3 + k * 5] >> 5 & 0xfffff;
		ds8 |= to == pbaOut + 49, ds4 |= to == pbaOut + 52;
	}
	out[modeOut + 1] |= (ds8 ? 0 : 1U << 10) | (ds4 ? 0 : 1U << 11);
	r[0] = record[0], r[1] = record[1], r[2] = record[2];
	memset(r + 3 + entries * 5, 0, (length - 3 - entries * 5) * 4);
	o.relocWords = length;
	o.reason = "converted";
	return true;
}

} // namespace NyvaAvcEnc
