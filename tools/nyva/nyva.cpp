// Tahoe AppleGVA front for the TGL VA driver.
//
// AppleGVA on Tahoe expects two things the TGL VA driver predates:
//  - the accelerator description returned in metadata+8 uses 0x438-byte codec
//    entries, with an extra 8-byte field at 0x20 (a copy of the field at 0x18);
//    the driver builds 0x428-byte entries;
//  - GetDriverParameter answers tag 0xe with that description;
//  - the H.264 SPS passed with each frame has two more dwords before
//    level_idc (constraint_set4/5), shifting every later field by 8.
// The driver's own media kernels (TNR, checksum, statistics, scaler...) are
// Gen11 ISA; Gen12 rebuilds placed in Resources replace them when present.
// Load the driver, convert its description and SPS, and answer tag 0xe here.
#include <dlfcn.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include <malloc/malloc.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#include "vdenc_gen12.hpp"
#include "hevcenc_gen12.hpp"
#include "avcenc_gen12.hpp"
#include <cstdio>
#include <map>
#include <syslog.h>
#include <utility>

extern "C" int AVD_CreateAVDAccelerator(void **, const void *, void *);

namespace {

using Create = int (*)(void **accelerator, const void *input, void *metadata);
using Destroy = int (*)(void *accelerator);
using GetParameter = int (*)(void *self, void *parameters);
using Decode = int (*)(void *self, void *frames, void *out);

Create driverCreate;
Destroy driverDestroy;
GetParameter driverGetParameter;
Decode driverDecode;
uintptr_t driverBase;
std::mutex lock;
std::map<void *, void *> descriptions; // accelerator -> converted description
std::map<void *, uint8_t *> spsCopies; // Tahoe SPS -> driver-layout copy

constexpr size_t slots = 0x23, oldEntry = 0x428, newEntry = 0x438;

struct Description {
	uint8_t head[0x10];
	uint32_t count;
	uint32_t pad;
	uint8_t **slot;
};

// Old: entry[0x428] linked through entry+0x428. New: entry[0x438] linked
// through entry+0x430, field 0x18 duplicated at 0x20, rest shifted by 8.
uint8_t *convert(const Description *old, const uint8_t *extra = nullptr) {
	if (!old || old->count != slots || !old->slot) return nullptr;
	size_t entries = 0;
	for (size_t i = 0; i < slots; i++)
		for (auto *e = old->slot[i]; e; e = *reinterpret_cast<uint8_t **>(e + oldEntry))
			entries++;
	const size_t total = slots + (extra ? 1 : 0);
	auto *out = static_cast<uint8_t *>(calloc(1, 0x20 + total * 8 + (entries + (extra ? 1 : 0)) * newEntry));
	if (!out) return nullptr;
	memcpy(out, old, 0x20);
	auto *slot = reinterpret_cast<uint8_t **>(out + 0x20);
	reinterpret_cast<Description *>(out)->slot = slot;
	reinterpret_cast<Description *>(out)->count = static_cast<uint32_t>(total);
	auto *next = out + 0x20 + total * 8;
	if (extra) {
		// Already in the new layout (ICL driver), alone in the last slot.
		slot[slots] = next + entries * newEntry;
		memcpy(slot[slots], extra, newEntry);
		*reinterpret_cast<uint8_t **>(slot[slots] + 0x430) = nullptr;
	}
	for (size_t i = 0; i < slots; i++) {
		uint8_t **link = &slot[i];
		for (auto *e = old->slot[i]; e; e = *reinterpret_cast<uint8_t **>(e + oldEntry)) {
			*link = next;
			memcpy(next, e, 0x20);
			memcpy(next + 0x20, e + 0x18, 8);
			memcpy(next + 0x28, e + 0x20, oldEntry - 0x20);
			link = reinterpret_cast<uint8_t **>(next + 0x430);
			next += newEntry;
		}
		*link = nullptr;
	}
	return out;
}

struct Entry { uint32_t tag; uint32_t pad; void *value; };
struct Parameters { uint32_t count; uint32_t pad; Entry *entry; };

int getParameter(void *self, void *raw) {
	auto *parameters = static_cast<Parameters *>(raw);
	void *description = nullptr;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = descriptions.find(*static_cast<void **>(self));
		if (it != descriptions.end()) description = it->second;
	}
	uint32_t forwarded = 0;
	for (uint32_t i = 0; i < parameters->count; i++) {
		if (parameters->entry[i].tag == 0xe) {
			if (!description) return 0xb;
			parameters->entry[i].value = description;
		} else {
			forwarded++;
		}
	}
	if (!forwarded) return 0;
	if (forwarded == parameters->count) return driverGetParameter(self, raw);
	Entry rest[forwarded];
	uint32_t n = 0;
	for (uint32_t i = 0; i < parameters->count; i++)
		if (parameters->entry[i].tag != 0xe) rest[n++] = parameters->entry[i];
	Parameters sub {forwarded, 0, rest};
	int result = driverGetParameter(self, &sub);
	n = 0;
	for (uint32_t i = 0; i < parameters->count; i++)
		if (parameters->entry[i].tag != 0xe) parameters->entry[i] = rest[n++];
	return result;
}

// Driver SPS: Tahoe's layout without the dwords at 0x1c and 0x20. Each frame
// points at its picture (+0x20), which points at the SPS (+0x420).
constexpr size_t picturePointer = 0x20, spsPointer = 0x420, spsGap = 0x1c, spsShift = 8;

uint8_t *driverSps(uint8_t *sps) {
	const size_t size = malloc_size(sps);
	if (size < 0x880) return nullptr;
	std::lock_guard<std::mutex> guard(lock);
	auto &copy = spsCopies[sps];
	if (!copy) copy = static_cast<uint8_t *>(calloc(1, size));
	if (!copy) return nullptr;
	memcpy(copy, sps, spsGap);
	memcpy(copy + spsGap, sps + spsGap + spsShift, size - spsGap - spsShift);
	return copy;
}

using SetParameters = int (*)(void *self, void *parameters);
SetParameters driverSetParameters;

// AppleGVA sets parameter kind 1 (stream out) on the H.264 encoder, which
// the driver's encoder does not implement; accept it without forwarding.
int setParameters(void *self, void *raw) {
	auto *parameters = static_cast<Parameters *>(raw);
	if (parameters && parameters->count == 1 && parameters->entry &&
	    *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(parameters->entry) + 0x20) == 1)
		return 0;
	return driverSetParameters(self, raw);
}

struct Frames { uint32_t count; uint32_t pad; uint8_t **frame; };

// Tahoe's VDEnc H.264 frame (job type 0x20, value 0x4000) and the layout the
// driver's VDEnc encoder reads: same SPS/PPS/slice objects, moved fields.
template <typename T> T &at(uint8_t *p, size_t o) { return *reinterpret_cast<T *>(p + o); }
void saveWords(const char *what, int n, const uint32_t *words, uint32_t count) {
	char path[640] {};
	confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path));
	snprintf(path + strlen(path), sizeof(path) - strlen(path), "nyva-%s-%02d.bin", what, n);
	if (FILE *f = fopen(path, "wb")) {
		fwrite(words, 4, count, f);
		fclose(f);
	}
}
uint8_t *driverEncodeFrame(uint8_t *t) {
	auto *d = static_cast<uint8_t *>(calloc(1, 0x4b0));
	if (!d) return nullptr;
	memcpy(d, t, 0x10);
	at<uint64_t>(d, 0x8) = at<uint64_t>(t, 0x30);    // input surface
	at<uint64_t>(d, 0x478) = at<uint64_t>(t, 0x40);  // bitstream
	at<uint64_t>(d, 0x410) = at<uint64_t>(t, 0x448); // SPS
	at<uint64_t>(d, 0x418) = at<uint64_t>(t, 0x450); // PPS
	at<uint32_t>(d, 0x420) = at<uint32_t>(t, 0x458); // slice count
	at<uint64_t>(d, 0x428) = at<uint64_t>(t, 0x460);
	at<uint64_t>(d, 0x430) = at<uint64_t>(t, 0x468); // slices
	at<uint64_t>(d, 0x440) = at<uint64_t>(t, 0x480);
	at<uint32_t>(d, 0x454) = at<uint32_t>(t, 0x478); // reconstructed picture index
	at<uint64_t>(d, 0x480) = at<uint64_t>(t, 0x470);
	at<uint64_t>(d, 0x488) = at<uint64_t>(t, 0x4a0); // coded size out
	return d;
}

// AppleGVA's type-2 0x800 (scaler) job copies or scales app-owned frames
// (encoder input, VTPixelTransferSession). The driver's video processor needs
// VEBOX, which this device does not have. Let the driver run the job as a
// same-surface no-op (it still hands out the completion stamp AppleGVA waits
// on) and do the work on the CPU for 4:2:0 biplanar surfaces.
struct Rect { double x, y, width, height; };
struct ScaleJob { IOSurfaceRef source; Rect from; IOSurfaceRef target; Rect to; };
struct ScaleWork { ScaleJob *job; IOSurfaceRef target; Rect to; };

bool biplanar420(IOSurfaceRef s) {
	const OSType f = IOSurfaceGetPixelFormat(s);
	return IOSurfaceGetPlaneCount(s) == 2 && (f == '420v' || f == '420f');
}

// Bilinear resample of one plane with `channels` interleaved bytes per pixel.
void resample(const uint8_t *src, size_t srcPitch, double sx, double sy, double sw, double sh,
              uint8_t *dst, size_t dstPitch, size_t dx, size_t dy, size_t dw, size_t dh, size_t channels,
              size_t srcW, size_t srcH) {
	if (!dw || !dh || !srcW || !srcH) return;
	const double fx = sw / dw, fy = sh / dh;
	for (size_t y = 0; y < dh; y++) {
		const double v = std::max(0.0, sy + (y + 0.5) * fy - 0.5);
		const size_t y0 = std::min(static_cast<size_t>(v), srcH - 1), y1 = std::min(y0 + 1, srcH - 1);
		const uint32_t wy = static_cast<uint32_t>((v - y0) * 256);
		const uint8_t *r0 = src + y0 * srcPitch, *r1 = src + y1 * srcPitch;
		uint8_t *out = dst + (dy + y) * dstPitch + dx * channels;
		for (size_t x = 0; x < dw; x++) {
			const double u = std::max(0.0, sx + (x + 0.5) * fx - 0.5);
			const size_t x0 = std::min(static_cast<size_t>(u), srcW - 1), x1 = std::min(x0 + 1, srcW - 1);
			const uint32_t wx = static_cast<uint32_t>((u - x0) * 256);
			for (size_t c = 0; c < channels; c++) {
				const uint32_t a = r0[x0 * channels + c] * (256 - wx) + r0[x1 * channels + c] * wx;
				const uint32_t b = r1[x0 * channels + c] * (256 - wx) + r1[x1 * channels + c] * wx;
				out[x * channels + c] = static_cast<uint8_t>((a * (256 - wy) + b * wy + 32768) >> 16);
			}
		}
	}
}

void scaleSurface(IOSurfaceRef from, const Rect &a, IOSurfaceRef to, const Rect &b) {
	IOSurfaceLock(from, kIOSurfaceLockReadOnly, nullptr);
	IOSurfaceLock(to, 0, nullptr);
	for (size_t p = 0; p < 2; p++) {
		auto *src = static_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(from, p));
		auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(to, p));
		if (!src || !dst) continue;
		const size_t dstPitch = IOSurfaceGetBytesPerRowOfPlane(to, p), dstH = IOSurfaceGetHeightOfPlane(to, p);
		const double k = p ? 0.5 : 1.0; // chroma plane: half resolution, 2 bytes per sample
		const size_t dx = static_cast<size_t>(b.x * k), dy = static_cast<size_t>(b.y * k);
		const size_t dw = std::min(static_cast<size_t>(b.width * k), IOSurfaceGetWidthOfPlane(to, p) - std::min(dx, IOSurfaceGetWidthOfPlane(to, p)));
		const size_t dh = std::min(static_cast<size_t>(b.height * k), dstH - std::min(dy, dstH));
		resample(src, IOSurfaceGetBytesPerRowOfPlane(from, p), a.x * k, a.y * k, a.width * k, a.height * k,
		         dst, dstPitch, dx, dy, dw, dh, p ? 2 : 1, IOSurfaceGetWidthOfPlane(from, p), IOSurfaceGetHeightOfPlane(from, p));
		// The GPU reads this surface without snooping the CPU caches.
		for (size_t o = 0; o < dstH * dstPitch; o += 64)
			__builtin_ia32_clflush(dst + o);
	}
	__builtin_ia32_mfence();
	IOSurfaceUnlock(to, 0, nullptr);
	IOSurfaceUnlock(from, kIOSurfaceLockReadOnly, nullptr);
}

// Runs a decode call with its scaler jobs as same-surface no-ops, then scales
// on the CPU (scales: one per job).
int decodeScaled(Decode original, void *self, void *raw, void *out, ScaleWork *scales) {
	auto *frames = static_cast<Frames *>(raw);
	const uint32_t count = frames && frames->frame ? frames->count : 0;
	for (uint32_t i = 0; i < count; i++) {
		auto *job = frames->frame[i];
		auto *scale = at<uint32_t>(job, 0) == 2 && at<uint64_t>(job, 8) == 0x800 ? at<ScaleJob *>(job, 0x20) : nullptr;
		scales[i] = {};
		if (!scale || !scale->source || !scale->target || !biplanar420(scale->source) || !biplanar420(scale->target)) continue;
		scales[i] = {scale, scale->target, scale->to};
		scale->target = scale->source;
		scale->to = scale->from;
	}
	const int result = original(self, raw, out);
	for (uint32_t i = 0; i < count; i++) {
		auto &w = scales[i];
		if (!w.job) continue;
		w.job->target = w.target;
		w.job->to = w.to;
		if (!result) scaleSurface(w.job->source, w.job->from, w.target, w.to);
		else syslog(LOG_ERR, "nyva: scaler no-op failed %d (%gx%g -> %gx%g)", result, w.job->from.width, w.job->from.height,
		            w.to.width, w.to.height);
	}
	return result;
}

// The ICL driver's type-2 0x1000 job (frame analysis of the encoder's input,
// on the render engine) ends with a fence token (sideband 0x38000) on a video
// context command stream that the kernel retires as empty: it clears the
// fence slot (IGAccelVideoContext::endCommandStream, slot * 16) only for a
// stream with commands. The job's event pool (command +0x10: fence slots +0x28,
// bytes +0x30, recursive mutex +0xd8) takes a slot only when it is clear (iclva
// 0x213a6), so the job took all 32 slots, then failed (Command[0] err = 7,
// encoder restart). After the job returns, a set slot of its pool can only be
// such a leftover (the pool takes and submits a slot under its mutex).
void releaseJobFences(Frames *frames, uint32_t count) {
	static int logs;
	for (uint32_t i = 0; i < count; i++) {
		auto *job = frames->frame[i];
		if (!job || at<uint32_t>(job, 0) != 2 || at<uint64_t>(job, 8) != 0x1000) continue;
		auto *command = at<uint8_t *>(job, 0x18);
		auto *pool = command ? at<uint8_t *>(command, 0x10) : nullptr;
		auto *slots = pool ? at<uint32_t *>(pool, 0x28) : nullptr;
		const uint64_t bytes = pool ? at<uint64_t>(pool, 0x30) : 0;
		if (!slots || !bytes || bytes > 0x10000) continue;
		auto *lock = reinterpret_cast<pthread_mutex_t *>(pool + 0xd8);
		pthread_mutex_lock(lock);
		uint32_t released = 0;
		for (uint64_t k = 0; k < bytes / 16; k++)
			if (slots[k * 4] == 1) slots[k * 4] = 0, released++;
		pthread_mutex_unlock(lock);
		if (released && logs++ < 2) syslog(LOG_NOTICE, "nyva: analysis job fence slots released (%u)", released);
	}
}

// ICL main: the decode entry (table +0x58) with the CPU scaler.
Decode iclDecodeOriginal;
int iclDecode(void *self, void *raw, void *out) {
	auto *frames = static_cast<Frames *>(raw);
	const uint32_t count = frames && frames->frame ? frames->count : 0;
	ScaleWork scales[count ? count : 1];
	const int result = decodeScaled(iclDecodeOriginal, self, raw, out, scales);
	releaseJobFences(frames, count);
	return result;
}

int decode(void *self, void *raw, void *out) {
	auto *frames = static_cast<Frames *>(raw);
	const uint32_t count = frames && frames->frame ? frames->count : 0;
	uint8_t **slot[count ? count : 1], *saved[count ? count : 1];
	for (uint32_t i = 0; i < count; i++) {
		if (at<uint32_t>(frames->frame[i], 0) != 1) { slot[i] = nullptr; saved[i] = nullptr; continue; }
		auto *picture = *reinterpret_cast<uint8_t **>(frames->frame[i] + picturePointer);
		slot[i] = picture ? reinterpret_cast<uint8_t **>(picture + spsPointer) : nullptr;
		saved[i] = slot[i] ? *slot[i] : nullptr;
		if (auto *copy = saved[i] ? driverSps(saved[i]) : nullptr) *slot[i] = copy;
	}
	uint8_t *encodeFrame[count ? count : 1], *encodeSaved[count ? count : 1];
	for (uint32_t i = 0; i < count; i++) {
		auto *frame = frames->frame[i];
		auto *&picture = at<uint8_t *>(frame, picturePointer);
		encodeSaved[i] = picture;
		encodeFrame[i] = at<uint32_t>(frame, 0) == 0x20 && at<uint64_t>(frame, 8) == 0x4000 && picture ?
			driverEncodeFrame(picture) : nullptr;
		if (encodeFrame[i]) picture = encodeFrame[i];
	}
	ScaleWork scales[count ? count : 1];
	const int result = decodeScaled(driverDecode, self, raw, out, scales);
	static const bool trace = access("/tmp/nyva-trace", F_OK) == 0;
	for (uint32_t i = 0; trace && i < count; i++) {
		auto *job = frames->frame[i];
		const auto *scale = at<uint32_t>(job, 0) == 2 && at<uint64_t>(job, 8) == 0x800 ? at<ScaleJob *>(job, 0x20) : nullptr;
		const auto *size = encodeFrame[i] ? at<uint32_t *>(encodeSaved[i], 0x4a0) : nullptr;
		char from[5] = "----", to[5] = "----";
		for (int k = 0; scale && k < 4; k++) {
			from[k] = static_cast<char>(IOSurfaceGetPixelFormat(scale->source) >> (24 - 8 * k));
			to[k] = static_cast<char>(IOSurfaceGetPixelFormat(scale->target) >> (24 - 8 * k));
		}
		syslog(LOG_NOTICE, "nyva: job %u/%u type %x value %llx result %d coded %u scale %s -> %s", i, count, at<uint32_t>(job, 0),
		       static_cast<unsigned long long>(at<uint64_t>(job, 8)), result, size ? *size : 0, from, to);
	}
	for (uint32_t i = 0; i < count; i++) {
		if (slot[i]) *slot[i] = saved[i];
		if (encodeFrame[i]) {
			at<uint8_t *>(frames->frame[i], picturePointer) = encodeSaved[i];
			free(encodeFrame[i]);
		}
	}
	return result;
}

// AVD_* media contexts: vtable slot holding the kernel getter (which tail
// calls the heap loader at +0x2c566 with the Gen11 kernel) -> Gen12 file.
struct Kernel { uintptr_t slot; const char *name; void *data; uint32_t size; };
Kernel kernels[] = {
	{0x7543b8, "tnr"}, {0x754470, "checksum"}, {0x7545b8, "chromadeblock"},
	{0x754a18, "framestatistics"}, {0x754b60, "noisestatistics"}, {0x7550d8, "rvra1scaler"},
};
using LoadKernel = int (*)(void *self, const void *data, uint32_t size);

template <int I> int getKernel(void *self) {
	return reinterpret_cast<LoadKernel>(driverBase + 0x2c566)(self, kernels[I].data, kernels[I].size);
}
using GetKernel = int (*)(void *);
GetKernel getKernels[] = {getKernel<0>, getKernel<1>, getKernel<2>, getKernel<3>, getKernel<4>, getKernel<5>};

// H.264 VDEnc status: the encode frame call (vtable 0x754a68 slot +0x28) waits on
// the frame fence (IOAccelVideoContextFinishFenceEvent, ignoring its result) and
// reads the MFC byte count from a 0x38-byte entry of a cacheable CPU buffer
// (*(enc+0xb60) + index*0x38, index enc+0x6bb4) that the GPU writes without
// snooping. Write the CPU's zeroing back before the frame, and drop the lines
// again between the fence wait and the read, so the read sees the GPU's count.
using EncodeFrame = long (*)(void *, void *, void *, void *, void *, void *);
using FinishFence = int (*)(void *, void *, void *, void *, void *, void *);
EncodeFrame driverEncodeFrameCall;
FinishFence driverFinishFence;
thread_local uint8_t *encodingStatus;

void flushStatus(uint8_t *entry) {
	for (uintptr_t line = reinterpret_cast<uintptr_t>(entry) & ~63UL; line < reinterpret_cast<uintptr_t>(entry) + 0x38; line += 64)
		__builtin_ia32_clflush(reinterpret_cast<void *>(line));
	__builtin_ia32_mfence();
}

long encodeFrame(void *enc, void *a1, void *a2, void *a3, void *a4, void *a5) {
	auto *base = at<uint8_t *>(static_cast<uint8_t *>(enc), 0xb60);
	encodingStatus = base ? base + at<uint32_t>(static_cast<uint8_t *>(enc), 0x6bb4) * 0x38 : nullptr;
	if (encodingStatus) flushStatus(encodingStatus);
	static bool once;
	if (!once) { once = true; syslog(LOG_NOTICE, "nyva: encoder status hook active, entry %p", encodingStatus); }
	const long result = driverEncodeFrameCall(enc, a1, a2, a3, a4, a5);
	encodingStatus = nullptr;
	return result;
}

int finishFence(void *a, void *b, void *c, void *d, void *e, void *f) {
	const int result = driverFinishFence(a, b, c, d, e, f);
	if (encodingStatus) {
		if (result) syslog(LOG_ERR, "nyva: encode fence wait returned %#x", result);
		flushStatus(encodingStatus);
		// A zero byte count after the fence: is the GPU still writing the status?
		auto &count = *reinterpret_cast<volatile uint32_t *>(encodingStatus + 0x18);
		auto &marker = *reinterpret_cast<volatile uint32_t *>(encodingStatus + 0x28);
		if (!count) {
			const uint32_t before = marker;
			int waited = 0;
			for (; !count && waited < 200; waited++) {
				usleep(1000);
				flushStatus(encodingStatus);
			}
			syslog(LOG_ERR, "nyva: zero byte count after fence (result %#x, marker %#x -> %#x): %u after %d ms", result, before,
			       marker, count, waited);
		}
	}
	return result;
}

// AVC VDEnc: convert Apple's Gen9 batch to Gen12 before submission and
// replace its 0x8d00 relocation token with a generic 0x82 record
// (vdenc_gen12.hpp). The sizing slot (+0x30: encoder, frame, &batch dwords,
// &sideband dwords) reserves room for the larger batch; the builder (+0x60:
// encoder, frame, command buffer) writes the batch at command buffer +0x70
// and the token at +0x78, advancing both as cursors (+0x20: reserved end).
constexpr uint32_t kVdencHeadroom = 256, kTokenScratch = 0x1e8 / 4, kRecordWords = 320;
using SizeFrame = long (*)(void *, void *, uint32_t *, uint32_t *, void *, void *);
using BuildBatch = long (*)(void *, void *, void *, void *, void *, void *);
SizeFrame driverSizeFrame;
BuildBatch driverBuildBatch;
bool userVdenc;

long sizeFrame(void *enc, void *frame, uint32_t *batch, uint32_t *side, void *a4, void *a5) {
	const long result = driverSizeFrame(enc, frame, batch, side, a4, a5);
	if (userVdenc && batch) {
		*batch += kVdencHeadroom;
		at<uint32_t>(static_cast<uint8_t *>(enc), 0x6c1c) = *batch;
		// Later code places the fence record by the reserved size, so the
		// 0x82 record must fill exactly this much.
		if (side) *side += kRecordWords;
	}
	return result;
}

long buildBatch(void *enc, void *frame, void *cmd, void *a3, void *a4, void *a5) {
	auto *c = static_cast<uint8_t *>(cmd);
	uint32_t *batch = c ? at<uint32_t *>(c, 0x70) : nullptr, *side = c ? at<uint32_t *>(c, 0x78) : nullptr;
	const long result = driverBuildBatch(enc, frame, cmd, a3, a4, a5);
	if (!userVdenc || !batch || !side) return result;
	const long words = at<uint32_t *>(c, 0x70) - batch, room = at<uint32_t *>(c, 0x20) - batch;
	const long sideWords = at<uint32_t *>(c, 0x78) - side, sideRoom = at<uint32_t *>(c, 0x60) - side, tokenWords = side[0] >> 16;
	// Encoders run on several threads; the conversion buffers are shared.
	static std::mutex lock;
	static NyvaVdenc::Output out;
	static int logs;
	std::lock_guard<std::mutex> guard(lock);
	if (words <= 0 || words > 1024 || (side[0] & 0xffff) != 0x8d00 || tokenWords != sideWords ||
	    !NyvaVdenc::convert(batch, static_cast<size_t>(words), side, static_cast<size_t>(tokenWords), out) ||
	    static_cast<long>(out.words) + 1 + kTokenScratch > room || 4 + static_cast<long>(out.count) * 5 > kRecordWords ||
	    tokenWords + kRecordWords > sideRoom) {
		if (logs++ < 8)
			syslog(LOG_ERR, "nyva: VDEnc batch (%ld dwords, room %ld, token %lx) left to the kext: %s", words, room,
			       static_cast<unsigned long>(side[0]), out.reason);
		return result;
	}
	const long end = static_cast<long>(out.words), entries = static_cast<long>(out.count);
	memcpy(batch, out.batch, end * 4);
	batch[end] = 0x05000000;
	memset(batch + end + 1, 0, kTokenScratch * 4);
	at<uint32_t *>(c, 0x70) = batch + end + 1 + kTokenScratch;
	// Keep the 0x8d00 token for what only it does (resource binding with
	// updateResourceMappingCacheType); its fixed-offset patches land in the
	// scratch after MI_BATCH_BUFFER_END, and its status section is off.
	uint32_t *P = side + 2;
	P[0xc18 / 4] = P[0xc1c / 4] = static_cast<uint32_t>(end + 1);
	P[0xc10 / 4] = 0;
	P[0xc2c / 4] = 0;
	// Then the real relocations as a generic 0x82 record.
	uint32_t *r = side + tokenWords;
	r[0] = 0x8200 | kRecordWords << 16;
	r[1] = side[1];
	r[2] = 0; // mode: patch the batch at startDw
	memcpy(r + 3, out.relocs, entries * sizeof(out.relocs[0]));
	memset(r + 3 + entries * 5, 0, (kRecordWords - 3 - entries * 5) * 4);
	at<uint32_t *>(c, 0x78) = r + kRecordWords;
	static const bool save = access("/Users/Shared/nyva-enc-save", F_OK) == 0;
	static int saved;
	if (save && saved < 16) {
		saved++;
		saveWords("tglavc", saved, batch, static_cast<uint32_t>(end + 1));
		saveWords("tglavcrec", saved, r, kRecordWords);
	}
	if (logs++ < 4)
		syslog(LOG_NOTICE, "nyva: VDEnc batch %ld -> %ld dwords, %ld relocations", words, end, entries);
	return result;
}

// H.264 decode (codechal) submit, 0x64df0 (osInterface, command buffer, ...):
// patch-vadriver.py routes it through the pointer at 0x75f000; 0x2c13f runs
// the original. The decode MFX_SURFACE_STATE is relocated by this submission's
// 0x82 record: DW3 = ((pitch - 1) << 3) + delta, where Apple's delta carries
// Gen9's surface format and leaves the pitch one short (0x080ffffb: 1280 ->
// 0x081027f3); Gen12 needs PLANAR_420_8 (0x48000000) and DW5 (Cr Y offset)
// equal to DW4, which no entry writes. Edit the record before submission.
thread_local uint32_t *lastSlice; // newest HEVC slice state (hcpSlice below)
using Submit = long (*)(void *, void *, void *, void *, void *, void *);
Submit driverSubmit;

// A submission's batch (command buffer +0x148..+0x150) and its generic 0x82
// relocation record, which ends at the context's sideband cursor (os: *os +8 +
// index (os +8) * 0x15c0, sideband +0x20). Same layout in both VA drivers.
struct Submission { const uint32_t *batch, *batchEnd; uint32_t words; uint32_t *record; uint32_t length; uint32_t **cursor; };
bool findSubmission(void *os, void *cmd, Submission &s) {
	auto *o = static_cast<uint8_t *>(os);
	auto *ctx = o ? at<uint8_t *>(o, 0) : nullptr;
	if (!ctx || !cmd) return false;
	ctx += 8 + at<uint32_t>(o, 8) * 0x15c0;
	auto **sb = at<uint32_t **>(ctx, 0x20);
	s.batch = at<uint32_t *>(static_cast<uint8_t *>(cmd), 0x148);
	s.batchEnd = at<uint32_t *>(static_cast<uint8_t *>(cmd), 0x150);
	s.record = nullptr;
	if (sb && sb[0] && s.batch && s.batchEnd > s.batch)
		for (uint32_t *w = sb[0] - 1, n = 0; n < 4096; n++, w--)
			if ((*w & 0xffff) == 0x8200 && w + (*w >> 16) == sb[0]) { s.record = w; break; }
	s.words = s.batch && s.batchEnd > s.batch ? static_cast<uint32_t>(s.batchEnd - s.batch) : 0;
	s.length = s.record ? s.record[0] >> 16 : 0;
	s.cursor = s.record ? sb : nullptr;
	return true;
}

// The kernel applies the relocation entries up to the sideband's second
// cursor (sb[1], record + 3 + entries * 5), not up to the first invalid entry:
// a converter that adds entries must move it, or the extra ones (the last
// status stores) are never patched and write to GPU address 0.
void syncRecordCursor(const Submission &s) {
	if (!s.cursor || !s.record) return;
	uint32_t k = 3;
	while (k + 5 <= s.length && s.record[k] & 1) k += 5;
	if (s.cursor[1] >= s.record && s.cursor[1] <= s.record + s.length) s.cursor[1] = s.record + k;
}

void logWords(const char *what, int n, const uint32_t *w, uint32_t count) {
	for (uint32_t i = 0; i < count; i += 8)
		syslog(LOG_NOTICE, "nyva: %s %d +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", what, n, i * 4, w[i], i + 1 < count ? w[i + 1] : 0,
		       i + 2 < count ? w[i + 2] : 0, i + 3 < count ? w[i + 3] : 0, i + 4 < count ? w[i + 4] : 0, i + 5 < count ? w[i + 5] : 0,
		       i + 6 < count ? w[i + 6] : 0, i + 7 < count ? w[i + 7] : 0);
}


long submitDecode(void *os, void *cmd, void *a2, void *a3, void *a4, void *a5) {
	Submission sub {};
	if (!userVdenc || !findSubmission(os, cmd, sub)) return driverSubmit(os, cmd, a2, a3, a4, a5);
	const uint32_t *batch = sub.batch, *batchEnd = sub.batchEnd;
	uint32_t *record = sub.record;
	const uint32_t words = sub.words, length = sub.length;
	// HEVC batches (HCP_PIPE_MODE_SELECT, or HUC_PIPE_MODE_SELECT for HuC
	// slice parsing). The kext runs only those marked here (MI_NOOP with ID
	// 0x4e47 in the prologue's NOOP at dword 6) and ends the rest at their
	// first dword. /Users/Shared/nyva-hevc-dump logs the batch and its
	// relocation record and leaves it unmarked; only 4:2:0 decode (PLANAR_420_8
	// and P010 surfaces) runs.
	if (words && std::find_if(batch, batchEnd, [](uint32_t w) { return (w & 0xffff0000) == 0x73800000 || (w & 0xffff0000) == 0x75800000; }) != batchEnd) {
		static const bool hevcDump = access("/Users/Shared/nyva-hevc-dump", F_OK) == 0;
		static int dumps, logs;
		static const bool save = access("/Users/Shared/nyva-hcp-save", F_OK) == 0;
		static int saved;
		if (save && saved < 16) {
			saved++;
			saveWords("tglbatch", saved, batch, words);
			if (record) saveWords("tglrecord", saved, record, length);
		}
		if (hevcDump && dumps++ < 2) {
			logWords("hevc batch", dumps, batch, words);
			if (record) logWords("hevc record", dumps, record, length);
		}
		// The slice commands sit in a second-level batch at a PPGTT address,
		// but the driver's MI_BATCH_BUFFER_START leaves the address space bit
		// (8) at GGTT; the relocation entry for its address finds it.
		uint32_t surfaces = 0, planar420 = 0, starts = 0;
		for (uint32_t k = 3; k + 5 <= length && (record[k] & 1); k += 5) {
			const uint32_t type = record[k] >> 1 & 7, at = record[k] >> 5 & 0xfffff;
			if (type == 2 && at >= 2 && at < words && batch[at - 2] == 0x73810003) {
				surfaces++;
				const uint32_t format = record[k + 2] & 0xf8000000;
				planar420 += format == 0x20000000 || format == 0x68000000; // PLANAR_420_8, P010
			}
			if (type == 0 && at >= 1 && at < words && batch[at - 1] == 0x18c00001) {
				const_cast<uint32_t *>(batch)[at - 1] |= 0x100;
				starts++;
			}
		}
		const bool lastSet = lastSlice != nullptr;
		if (lastSlice) {
			lastSlice[2] &= ~0x07ff03ffU;
			lastSlice[3] |= 4;
			lastSlice = nullptr;
		}
		const bool run = !hevcDump && lastSet && surfaces && surfaces == planar420 && words > 6 && !batch[6];
		if (run) const_cast<uint32_t *>(batch)[6] = 0x00404e47;
		if (logs++ < 4)
			syslog(LOG_NOTICE, "nyva: HEVC batch %u dwords, %u/%u 4:2:0 surfaces, %u PPGTT batch starts, last slice %s: %s", words, planar420,
			       surfaces, starts, lastSet ? "set" : "missing", run ? "run" : "dropped");
		return driverSubmit(os, cmd, a2, a3, a4, a5);
	}
	// The decoder's MFX_PIPE_MODE_SELECT sets Extended Stream-Out Enable (DW1
	// bit 18) without a stream-out buffer, so the MFX writes to GPU address 0.
	for (uint32_t i = 0; i + 1 < words; i++)
		if (batch[i] == 0x70000003) const_cast<uint32_t *>(batch)[i + 1] &= ~0x40000U;
	if (!record) return driverSubmit(os, cmd, a2, a3, a4, a5);
	uint32_t *chroma = nullptr, fixed = 0, k = 3;
	bool hasCr = false;
	for (; k + 5 < length && (record[k] & 1); k += 5) {
		const uint32_t type = record[k] >> 1 & 7, at = record[k] >> 5 & 0xfffff;
		if (type == 1 && at >= 3 && at < words && batch[at - 3] == 0x70010004 && (record[k + 2] & 0xf8000000) == 0x08000000) {
			record[k + 2] = 0x48000000 | (record[k + 2] & 7);
			fixed++;
		}
		if (type == 2 && at >= 4 && at + 1 < words && batch[at - 4] == 0x70010004) chroma = record + k;
		if (type == 2 && at >= 5 && at < words && batch[at - 5] == 0x70010004) hasCr = true;
	}
	if (chroma && !hasCr && k + 6 <= length) {
		memcpy(record + k, chroma, 5 * 4);
		record[k] += 1 << 5; // next dword: DW5
		record[k + 5] = 0;
		syncRecordCursor(sub);
	}
	static int logs;
	if (fixed && logs++ < 2)
		syslog(LOG_NOTICE, "nyva: decode surface relocations: %u DW3 to Gen12, DW5 %s", fixed, chroma && !hasCr ? "added" : "kept");
	return driverSubmit(os, cmd, a2, a3, a4, a5);
}

// HEVC decode surfaces: the driver's Gen12 AddHcpDecodeSurfaceStateCmd
// (0x192d20, two vtables) builds HCP_SURFACE_STATE on its stack and adds the
// DW1 (pitch) and DW2 (Cb row offset) relocations at the command buffer's
// write position, but never writes the command: the relocations then land on
// the next command, HCP_PIPE_BUF_ADDR_STATE's decoded picture address. Write
// the command there; the kernel fills DW1 and DW2 (surface ID and format come
// with the relocations), DW4 (compression) stays 0.
using HcpSurface = long (*)(void *, uint8_t *, uint8_t *);
using AddCommand = int (*)(uint8_t *, const void *, uint32_t);
HcpSurface driverHcpSurface;
long hcpSurface(void *self, uint8_t *buffer, uint8_t *params) {
	const long result = driverHcpSurface(self, buffer, params);
	// Without relocations (osInterface +0x70 bit 0 clear) DW1/DW2 would need
	// the driver's own values; that mode is not used with AppleGVA.
	auto *os = at<uint8_t *>(static_cast<uint8_t *>(self), 8);
	if (result || !buffer || !os || !(os[0x70] & 1)) return result;
	const uint32_t command[5] = {0x73810003, 0, 0, 0xffff, 0}; // DW3: default alpha, as media-driver
	const int added = reinterpret_cast<AddCommand>(driverBase + 0x41300)(buffer, command, sizeof(command));
	static int logs;
	if (logs++ < 2) syslog(LOG_NOTICE, "nyva: HEVC surface state %u (mode %u) written at dword %u (%d)", params ? params[0x12] & 0xf : 0,
	                       params ? at<uint32_t>(params, 0) : 0,
	                       at<uint32_t>(buffer, 0x158) / 4 - 5, added);
	return added;
}

// HEVC decode slices (Gen12 AddHcpDecodeSliceStateCmd 0x198f90, two
// vtables): the driver never sets bLastSlice, and derives the next slice's
// start from a CTU count it leaves 0. HCP then waits for a slice that never
// comes and the frame's closing MI_FLUSH_DW never completes. Each slice gives
// its start (DW1) to the previous slice's next-slice start (DW2); submit sets
// LastSliceOfPic (DW3 bit 2) on the picture's final slice.
using HcpSlice = long (*)(void *, uint8_t *, uint8_t *);
HcpSlice driverHcpSlice;
long hcpSlice(void *self, uint8_t *buffer, uint8_t *state) {
	auto *slice = buffer ? at<uint32_t *>(buffer, 0x150) : nullptr;
	const long result = driverHcpSlice(self, buffer, state);
	if (result || !slice || slice[0] != 0x7394000b) return result;
	// A picture's first slice starts at CTB 0 (DW1 0).
	if (lastSlice && slice[1]) lastSlice[2] = (lastSlice[2] & ~0x07ff03ffU) | (slice[1] & 0x03ff03ffU);
	lastSlice = slice;
	return result;
}

template <typename T> bool replacePointer(uintptr_t offset, T replacement, T &original, uintptr_t base = 0) {
	const long page = getpagesize();
	auto *slot = reinterpret_cast<T *>((base ? base : driverBase) + offset);
	auto start = reinterpret_cast<uintptr_t>(slot) & ~(page - 1);
	if (mprotect(reinterpret_cast<void *>(start), page, PROT_READ | PROT_WRITE)) return false;
	original = *slot;
	*slot = replacement;
	return true;
}

void replaceKernels(const char *bundle) {
	const long page = getpagesize();
	for (size_t i = 0; i < sizeof(kernels) / sizeof(*kernels); i++) {
		char path[1024];
		snprintf(path, sizeof(path), "%s/Contents/Resources/%s.gen12", bundle, kernels[i].name);
		FILE *f = fopen(path, "rb");
		if (!f) continue;
		fseek(f, 0, SEEK_END);
		long size = ftell(f);
		fseek(f, 0, SEEK_SET);
		void *data = size > 0 ? malloc(size) : nullptr;
		if (!data || fread(data, 1, size, f) != static_cast<size_t>(size)) {
			fclose(f);
			free(data);
			continue;
		}
		fclose(f);
		kernels[i].data = data;
		kernels[i].size = static_cast<uint32_t>(size);
		auto *slot = reinterpret_cast<GetKernel *>(driverBase + kernels[i].slot);
		auto start = reinterpret_cast<uintptr_t>(slot) & ~(page - 1);
		if (mprotect(reinterpret_cast<void *>(start), page, PROT_READ | PROT_WRITE)) continue;
		*slot = getKernels[i];
		mprotect(reinterpret_cast<void *>(start), page, PROT_READ);
		syslog(LOG_NOTICE, "nyva: Gen12 %s kernel (%ld bytes)", kernels[i].name, size);
	}
}

// The description, SPS and encode job layouts converted here are AppleGVA's
// (AppleGVAHEVCEncoder in VTEncoderXPCService talks to the driver the same
// way). Minor macOS updates rebuild them from the same source version, so check
// that rather than the image itself; another version makes VideoToolbox fall
// back to software instead of handing the driver mismatched structures.
constexpr struct {
	const char *suffix;
	uint64_t version;
} testedClients[] = {
	{"/AppleGVA.framework/Versions/A/AppleGVA", 113ULL << 40 | 56ULL << 30}, // 113.56
	{"/AppleGVAHEVCEncoder.bundle/Contents/MacOS/AppleGVAHEVCEncoder", 93ULL << 40}, // 93.0
};

bool appleGvaTested() {
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);
		for (const auto &client : testedClients) {
			const size_t length = strlen(client.suffix);
			if (!name || strlen(name) < length || strcmp(name + strlen(name) - length, client.suffix)) continue;
			auto *header = reinterpret_cast<const mach_header_64 *>(_dyld_get_image_header(i));
			auto *command = reinterpret_cast<const load_command *>(header + 1);
			for (uint32_t c = 0; c < header->ncmds; c++) {
				if (command->cmd == LC_SOURCE_VERSION) {
					uint64_t version = reinterpret_cast<const source_version_command *>(command)->version;
					if (version == client.version) return true;
					syslog(LOG_ERR, "nyva: %s %llu.%llu not tested, hardware video off", strrchr(name, '/') + 1, version >> 40,
					       version >> 30 & 0x3ff);
					return false;
				}
				command = reinterpret_cast<const load_command *>(reinterpret_cast<const uint8_t *>(command) + command->cmdsize);
			}
		}
	}
	syslog(LOG_ERR, "nyva: AppleGVA version not found, hardware video off");
	return false;
}

// VP9 decode: Tahoe's ICL VA driver (shipped with AppleGVA, same structures)
// serves the sessions that ask for VP9 (request type 1, value 0x1000); the
// TGL driver has no VP9. Its Gen11 HCP commands become Gen12 here:
// HCP_PIPE_MODE_SELECT gains DW6 and HCP_SURFACE_STATE DW4 (both 0), appended
// after the driver writes them, which keeps their relocation offsets. Offsets
// are of the 25G332 ICL driver; another build leaves VP9 off.
constexpr const char *iclPath = "/System/Library/Extensions/AppleIntelICLGraphicsVADriver.bundle/Contents/MacOS/AppleIntelICLGraphicsVADriver";
constexpr uintptr_t iclHcpVtable = 0x792250, iclAddCommand = 0x3dbb0, iclStructMethodSlot = 0x78a0c0, iclPoolInit = 0x8b26,
	iclPoolWrap = 0x8b43;
Create iclCreate;
Destroy iclDestroy;
uintptr_t iclBase;
int iclAdd(uint8_t *buffer, const void *words, uint32_t bytes) {
	return reinterpret_cast<int (*)(uint8_t *, const void *, uint32_t)>(iclBase + iclAddCommand)(buffer, words, bytes);
}
using HcpCommand = long (*)(void *, uint8_t *, void *);
HcpCommand iclPipeMode, iclSurface, iclBsd, iclVp9Bsd;
Submit iclSubmitOriginal;
using Any = long (*)(void *, void *, void *, void *, void *, void *);
std::map<void *, void *> twins; // TGL accelerator table -> ICL twin
// Sessions (fn0 creates one, fn1 destroys it, the rest take it as self) get an
// ICL twin too; after a VP9 fn2 the session's calls go to the twin.
// Only fn2 tells a VP9 session (AppleGVA has already allocated its bitstream
// buffer pool on the TGL session with fn5: input {u32 kind, ..., u32 count
// +0x14, address array +0x18}). fn2 allocates the same pool on the twin, and
// each VP9 submission copies its bitstream from the TGL buffer AppleGVA wrote.
struct Session {
	void *icl;
	bool vp9;
	uint8_t pool[0x20];
	void *tglBuffer;
};
thread_local Session *vp9Session; // the routed session whose ICL call is running
std::map<void *, Session> sessions;
Any tglFn[16], iclFn[16];

// The ICL (Gen11) VP9 batch on Gen12: the prologue becomes the TGL driver's
// (MI_FORCE_WAKEUP, the status MI_STORE_DATA_IMM moved up to free dword 6 for
// the kext's marker), MI stores get the GGTT bit, PIPE_BUF_ADDR loses the
// Gen11 attribute bit 10 and takes the Gen12 deblocking row-store offset.
// Returns whether the batch is safe to run.
bool iclMain();
bool iclToGen12(const Submission &sub) {
	auto *b = const_cast<uint32_t *>(sub.batch);
	const uint32_t n = sub.words;
	if (n < 16 || b[0] != 0x13000082 || b[4] || b[5] != 0x10000002 || !sub.record) return false;
	uint32_t *status = nullptr;
	for (uint32_t i = 3; i + 5 <= sub.length && sub.record[i] & 1; i += 5)
		if ((sub.record[i] >> 5 & 0xfffff) == 6) status = &sub.record[i];
	if (!status) return false;
	*status = (*status & ~(0xfffffu << 5)) | 3 << 5;
	const uint32_t prologue[10] = {0x0e800000, 0x03000100, 0x10400002, b[6], b[7], b[8], 0, 0, 0, 0};
	memcpy(b, prologue, sizeof(prologue));
	bool pipeMode = false, control = false, surface = false, pba = false, bitstream = false;
	uint32_t width = 0;
	for (uint32_t i = 10; i < n;) {
		const uint32_t h = b[i];
		uint32_t length = 1;
		if (h >> 29 == 0) {
			const uint32_t op = h >> 23 & 0x3f;
			if (op == 0x0a) break;
			if (op == 0x20 || op == 0x24) b[i] = h | 0x00400000;
			if (op == 0x20) length = (h & 0x3ff) + 2;
			else if (op == 0x24 || op == 0x31 || op == 0x1d) length = (h & 0xff) + 2;
			else if (op == 0x26) length = (h & 0x3f) + 2;
		} else if (h >> 29 == 3) {
			length = h >> 16 == 0x6800 ? 1 : (h & 0xfff) + 2;
			if (h == 0x738a0001) control = true;
			if (h == 0x73800005) pipeMode = true;
			if (h == 0x73810003 && i + 2 < n) surface = (b[i + 2] & 0xf8000000) == 0x20000000 || (b[i + 2] & 0xf8000000) == 0x68000000; // PLANAR_420_8, P010
			if (h == 0x73b0000a && i + 1 < n) width = (b[i + 1] & 0x3fff) + 1;
			// The bitstream within the pool's buffer (the twin's pool entry wraps
			// the TGL pool's client memory, which AppleGVA fills).
			if (h == 0x73a00001 && i + 2 < n &&
			    (iclMain() || (vp9Session && static_cast<uint64_t>(b[i + 1]) + b[i + 2] <= at<uint32_t>(vp9Session->pool, 8))))
				bitstream = true;
			if (h == 0x73820077 && i + 121 <= n) {
				// Memory attributes (MOCS) as the TGL VA driver sets them for its
				// HCP surfaces (0x1a pictures/metadata, 0xe the rest); with the
				// Linux media driver's 6/0xa the decoded picture never became
				// CPU-visible on the ICL accelerator. The row-store cache select
				// bit stays.
				static const uint8_t attributes[] = {3, 6, 9, 12, 15, 18, 21, 24, 27, 30, 33, 36, 53, 56, 59, 62, 65, 82, 85, 88, 91,
					94, 97, 100, 103, 106, 109, 112, 115, 118};
				for (const uint32_t j : attributes)
					b[i + j] = (b[i + j] & 0x1000) | (j == 3 || j == 18 || j == 21 || j == 33 || j == 82 ? 0x1a : 0xe);
				// Row stores the driver keeps in the internal cache, at their
				// Gen12 offsets (deblocking line, metadata line).
				if (b[i + 6] & 0x1000) b[i + 4] = 0x6000;
				if (b[i + 15] & 0x1000) b[i + 13] = 0x1000;
				pba = true;
			}
			if (h == 0x7383001b && i + 4 < n) b[i + 3] = 6;
		} else return false;
		i += length;
	}
	return pipeMode && control && surface && pba && bitstream && width && width <= 4096;
}

// The ICL VA driver as the only driver (/Users/Shared/nyva-iclmain while it is
// brought up): every session runs on it, no TGL driver.
// Tahoe's ICL VA driver is the media driver whenever the accelerator runs the
// ICL personality (its Metal plugin is NootedYellow's ICL front);
// /Users/Shared/nyva-tgl keeps the TGL VA driver there for comparison.
bool iclMain() {
	static const bool main = [] {
		if (access("/Users/Shared/nyva-tgl", F_OK) == 0) return false;
		bool icl = false;
		const io_service_t accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IntelAccelerator"));
		if (!accelerator) return false;
		if (auto name = static_cast<CFStringRef>(IORegistryEntryCreateCFProperty(accelerator, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0))) {
			icl = CFGetTypeID(name) == CFStringGetTypeID() && CFStringFind(name, CFSTR("ICL"), 0).location != kCFNotFound;
			CFRelease(name);
		}
		IOObjectRelease(accelerator);
		return icl;
	}();
	return main;
}

// The ICL (Gen11) H.264 decode batch on Gen12 (MFX): the prologue and MI stores
// as for VP9; MFX_PIPE_BUF_ADDR_STATE loses the Gen11 attribute bit 10, its
// pictures take MOCS 0x1a and the internal row stores (intra, deblocking)
// their Gen12 offsets; BSP_BUF_BASE_ADDR's (bitstream row store) likewise.
// MFX_SURFACE_STATE DW5 (Cr offset) is DW4 on 4:2:0, relocated like it.
void avcDecodeToGen12(const Submission &sub) {
	static int logs;
	auto *b = const_cast<uint32_t *>(sub.batch);
	const uint32_t n = sub.words;
	const char *reason = nullptr;
	uint32_t *status = nullptr;
	if (n < 16 || b[0] != 0x13000082 || b[4] || b[5] != 0x10000002 || !sub.record) reason = "prologue";
	for (uint32_t i = 3; !reason && i + 5 <= sub.length && sub.record[i] & 1; i += 5)
		if ((sub.record[i] >> 5 & 0xfffff) == 6) status = &sub.record[i];
	if (!reason && !status) reason = "status";
	bool pipeMode = false, pba = false, bsp = false, surface = false;
	uint32_t surfaceAt = 0;
	for (uint32_t i = 10; !reason && i < n;) {
		const uint32_t h = b[i];
		uint32_t length = 1;
		if (h >> 29 == 0) {
			const uint32_t op = h >> 23 & 0x3f;
			if (op == 0x0a) break;
			if (op == 0x20 || op == 0x24) b[i] = h | 0x00400000;
			if (op == 0x20) length = (h & 0x3ff) + 2;
			else if (op == 0x24 || op == 0x31 || op == 0x1d) length = (h & 0xff) + 2;
			else if (op == 0x26) length = (h & 0x3f) + 2;
		} else if (h >> 29 == 3) {
			length = h >> 16 == 0x6800 ? 1 : (h & 0xfff) + 2;
			if (i + length > n) { reason = "truncated"; break; }
			if ((h >> 16) >= 0x7080 && (h >> 16) < 0x7100) { // VDENC_*: an encode batch
				reason = "VDEnc command";
				break;
			}
			if (h == 0x70000003) {
				if (b[i + 1] & 0x10) { reason = "encode"; break; } // MFX_PIPE_MODE_SELECT CodecSelect
				b[i + 1] &= ~0x40000U; // extended stream-out without a buffer
				pipeMode = true;
			} else if (h == 0x70010004) {
				surface = true;
				surfaceAt = i;
			} else if (h == 0x70020042) {
				b[i + 6] &= ~0x400U;
				if (b[i + 13] == 0x4000) b[i + 13] = 0x8000;
				if (b[i + 16] == 0x6000) b[i + 16] = 0xc000;
				b[i + 51] = 0x1a;
				pba = true;
			} else if (h == 0x70040008) {
				if (b[i + 4] == 0x2000) b[i + 4] = 0x4000;
				bsp = true;
			}
		} else {
			reason = "command";
		}
		i += length;
	}
	if (!reason && !(pipeMode && pba && bsp && surface)) reason = "incomplete";
	if (!reason) {
		*status = (*status & ~(0xfffffu << 5)) | 3 << 5;
		const uint32_t prologue[10] = {0x0e800000, 0x03000200, 0x10400002, b[6], b[7], b[8], 0, 0, 0, 0};
		memcpy(b, prologue, sizeof(prologue));
		// DW5 = DW4 (a second relocation entry for the Cb/Cr offset) when the
		// driver leaves it 0.
		uint32_t *cb = nullptr, k = 3;
		bool cr = false;
		for (; k + 5 <= sub.length && sub.record[k] & 1; k += 5) {
			const uint32_t to = sub.record[k] >> 5 & 0xfffff;
			if (to == surfaceAt + 4) cb = &sub.record[k];
			if (to == surfaceAt + 5) cr = true;
		}
		if (!cr && !b[surfaceAt + 5]) {
			if (!cb) {
				b[surfaceAt + 5] = b[surfaceAt + 4];
			} else if (k + 6 <= sub.length) {
				memcpy(&sub.record[k], cb, 5 * 4);
				sub.record[k] += 1 << 5;
				sub.record[k + 5] = 0;
			}
		}
		b[6] = 0x00404e47;
	}
	static const bool dump = access("/Users/Shared/nyva-avc-dump", F_OK) == 0;
	if (dump && logs < 2) {
		logWords("avc batch", logs, sub.batch, n);
		if (sub.record) logWords("avc record", logs, sub.record, sub.length);
	}
	if (logs++ < 4)
		syslog(LOG_NOTICE, "nyva: H.264 decode batch %u dwords: %s", n, reason ? reason : "converted, run");
}

// The ICL (Gen11) HEVC decode batch on Gen12 (HCP; PIC_STATE and SLICE_STATE
// already extended as the driver writes them): the prologue and MI stores as
// for VP9; HCP_PIPE_BUF_ADDR_STATE's memory attributes and internal row-store
// cache offsets as the Gen12 driver programs them (mhw_vdbox_g12_X.h,
// RowStoreCacheAddrHEVC, 64-byte units: 4:2:0/4:2:2 up to 4096 wide), including
// the SAO row store, which Gen11 has no cache for and the driver leaves at
// address 0.
void hevcDecodeToGen12(const Submission &sub) {
	static int logs;
	auto *b = const_cast<uint32_t *>(sub.batch);
	const uint32_t n = sub.words;
	const char *reason = nullptr;
	uint32_t *status = nullptr;
	if (n < 16 || b[0] != 0x13000082 || b[4] || b[5] != 0x10000002 || !sub.record) reason = "prologue";
	for (uint32_t i = 3; !reason && i + 5 <= sub.length && sub.record[i] & 1; i += 5)
		if ((sub.record[i] >> 5 & 0xfffff) == 6) status = &sub.record[i];
	if (!reason && !status) reason = "status";
	uint32_t pba = 0, pic = 0, slices = 0, ctb = 0, width = 0, surfaceAt[2] = {}, surfaces = 0;
	bool control = false, pipeMode = false, surface = false, reference = false, chroma = false;
	for (uint32_t i = 10; !reason && i < n;) {
		const uint32_t h = b[i];
		uint32_t length = 1;
		if (h >> 29 == 0) {
			const uint32_t op = h >> 23 & 0x3f;
			if (op == 0x0a) break;
			if (op == 0x20 || op == 0x24) b[i] = h | 0x00400000;
			if (op == 0x20) length = (h & 0x3ff) + 2;
			else if (op == 0x24 || op == 0x31 || op == 0x1d) length = (h & 0xff) + 2;
			else if (op == 0x26) length = (h & 0x3f) + 2;
		} else if (h >> 29 == 3) {
			length = h >> 16 == 0x6800 ? 1 : (h & 0xfff) + 2;
			if (i + length > n) { reason = "truncated"; break; }
			if (h == 0x738a0001) control = true;
			else if (h == 0x73800005) pipeMode = true;
			else if (h == 0x73810003) {
				surfaceAt[surfaces < 2 ? surfaces++ : 1] = i;
				b[i + 3] = 0xffff; // default alpha, as the Gen12 driver
			}
			else if (h == 0x73820077) pba = i;
			else if (h == 0x7383001b) b[i + 3] = 0x1a;
			else if (h == 0x73900027) {
				pic = i;
				width = ((b[i + 1] & 0x7ff) + 1) << ((b[i + 2] & 3) + 3);
				ctb = 8U << (b[i + 2] >> 2 & 3);
				chroma = (b[i + 2] >> 29) == 1 || (b[i + 2] >> 29) == 2; // ChromaSubsampling 4:2:0, 4:2:2
			} else if (h == 0x73940009) {
				reason = "slice state not extended";
			} else if (h == 0x7394000b) {
				slices++;
			} else if (h == 0x73900024) {
				reason = "picture state not extended";
			}
		} else {
			reason = "command";
		}
		i += length;
	}
	for (uint32_t k = 3; !reason && surfaces == 2 && k + 5 <= sub.length && sub.record[k] & 1; k += 5) {
		const uint32_t to = sub.record[k] >> 5 & 0xfffff, format = sub.record[k + 2] & 0xf8000000;
		const bool planar = format == 0x20000000 || format == 0x68000000; // PLANAR_420_8, P010
		if (to == surfaceAt[0] + 2) surface = planar;
		if (to == surfaceAt[1] + 1) reference = (sub.record[k + 2] >> 28) == 5;
	}
	if (!reason && !(control && pipeMode && surface && reference && pba && pic && slices)) reason = "incomplete";
	if (!reason && (!width || width > 4096 || !chroma)) reason = "picture size or format";
	if (!reason) {
		uint32_t *p = b + pba;
		static const uint8_t attributes[] = {3, 6, 9, 12, 15, 18, 21, 24, 27, 30, 33, 36, 53, 56, 59, 62, 65, 82, 85, 88, 91, 94, 97, 100, 103,
			106, 109, 112, 115, 118};
		for (const uint32_t j : attributes) {
			uint32_t v = 0;
			if (j == 3 || j == 18 || j == 21 || j == 53) v = 0x1a;
			else if (j == 9 || j == 12) v = 0xe;
			else if (j == 27 || j == 30 || j == 33 || j == 82) v = 0x12;
			p[j] = v;
		}
		const bool large = ctb >= 32;
		p[4] = 256 * 64, p[5] = 0, p[6] = 0x1000;                      // deblocking line
		p[13] = 0, p[14] = 0, p[15] = 0x1000;                          // metadata line
		p[22] = 1280 * 64, p[23] = 0, p[24] = 0x1000;                  // SAO line
		p[95] = (large ? 1792 : 2048) * 64, p[96] = 0, p[97] = 0x1000; // SAO row store
		// Above 2048 wide the driver allocates row-store buffers (Gen11 has no
		// cache for them there) and relocates them into these dwords, which
		// wrote a memory address over the cache offset (corrupt pictures from
		// 2048 wide up). Gen12 caches them up to 4096 wide: those relocations go.
		uint32_t kept = 3;
		for (uint32_t k = 3; k + 5 <= sub.length && sub.record[k] & 1; k += 5) {
			const uint32_t to = sub.record[k] >> 5 & 0xfffff;
			if (to == pba + 4 || to == pba + 13 || to == pba + 22 || to == pba + 95) continue;
			if (kept != k) memmove(&sub.record[kept], &sub.record[k], 5 * 4);
			kept += 5;
		}
		for (uint32_t k = kept; k + 5 <= sub.length && sub.record[k] & 1; k += 5) memset(&sub.record[k], 0, 5 * 4);
		*status = (*status & ~(0xfffffu << 5)) | 3 << 5;
		const uint32_t prologue[10] = {0x0e800000, 0x03000100, 0x10400002, b[6], b[7], b[8], 0, 0, 0, 0};
		memcpy(b, prologue, sizeof(prologue));
		// Dry run (/Users/Shared/nyva-hevc-dry): converted and saved, but left
		// unmarked, so the kext ends it at its first dword.
		static const bool dry = access("/Users/Shared/nyva-hevc-dry", F_OK) == 0;
		static int saved;
		if (dry && saved < 6) {
			saved++;
			saveWords("hevcdry", saved, sub.batch, n);
			saveWords("hevcdryrec", saved, sub.record, sub.length);
		}
		if (!dry) b[6] = 0x00404e47;
	}
	if (logs++ < 4)
		syslog(LOG_NOTICE, "nyva: HEVC decode batch %u dwords, %u slices, %u wide: %s", n, slices, width, reason ? reason : "converted, run");
}

bool hevcEncoderClient();
// Apple's ICL wrapper reads its frame statistics from the ENC_PAK encoder
// after each Execute: dynamic_cast to CodechalEncHevcStateG11 (typeinfo
// 0x78fe18), then a resource at +0x17a38 (index byte +0x18220, 0x150 each)
// locked through the os interface (+0x220, unlocked +0x228). The VDEnc encoder
// gets a zeroed stand-in whose resource locks to zeroed memory.
constexpr uintptr_t iclDynamicCastSlot = 0x78a478, iclEncHevcType = 0x78fe18, standInSize = 0x18300, standInResource = 0x17a38,
	statisticsSize = 4 << 20;
uint8_t *standIn, *statistics;
using DynamicCast = void *(*)(const void *, const void *, const void *, long);
DynamicCast iclDynamicCast;
void *encDynamicCast(const void *object, const void *from, const void *to, long hint) {
	void *result = iclDynamicCast(object, from, to, hint);
	return !result && object && reinterpret_cast<uintptr_t>(to) == iclBase + iclEncHevcType ? standIn : result;
}
using Lock = void *(*)(void *, void *, void *);
using Unlock = int (*)(void *, void *);
Lock iclLock;
Unlock iclUnlock;
void *encLock(void *os, void *resource, void *flags) {
	return resource == standIn + standInResource ? statistics : iclLock(os, resource, flags);
}
int encUnlock(void *os, void *resource) { return resource == standIn + standInResource ? 0 : iclUnlock(os, resource); }


// HEVC encode batch -> Gen12 (hevcenc_gen12.hpp), rewritten in the command
// buffer (MOS_COMMAND_BUFFER: base +0x148, write pointer +0x150, offset
// +0x158, remaining bytes +0x15c) with its relocation record, then marked for
// the kext (dword 6). With /Users/Shared/nyva-hevcenc-dump nothing runs: the
// batches are saved to the temporary directory and go to the kernel empty.
bool hevcEncodeRun() {
	static const bool run = access("/Users/Shared/nyva-hevcenc-dump", F_OK) != 0;
	return run;
}
void hevcEncodeToGen12(void *cmd, const Submission &sub) {
	static std::mutex lock;
	static NyvaHevcEnc::Output out;
	static int saved, logs;
	std::lock_guard<std::mutex> guard(lock);
	auto *c = static_cast<uint8_t *>(cmd);
	const bool ok = NyvaHevcEnc::convert(sub.batch, sub.words, sub.record, sub.length, out);
	const long grow = ok ? static_cast<long>(out.words) - sub.words : 0;
	const bool fits = ok && at<uint32_t *>(c, 0x148) == sub.batch && at<int32_t>(c, 0x15c) >= grow * 4 &&
		at<int32_t>(c, 0x158) == static_cast<int32_t>(sub.words * 4);
	if (logs++ < 4)
		syslog(LOG_NOTICE, "nyva: HEVC encode batch %u -> %zu dwords (%s), offset %d remaining %d: %s", sub.words, out.words, out.reason,
		       at<int32_t>(c, 0x158), at<int32_t>(c, 0x15c), fits ? (hevcEncodeRun() ? "run" : "converted, dropped") : "dropped");
	if (!hevcEncodeRun() && saved < 40) {
		saved++;
		saveWords("encbatch", saved, sub.batch, sub.words);
		saveWords("encrecord", saved, sub.record, sub.length);
		if (fits) {
			saveWords("encconv", saved, out.batch, static_cast<uint32_t>(out.words));
			saveWords("encconvrec", saved, out.relocs, static_cast<uint32_t>(out.relocWords));
		}
	}
	if (!fits) return;
	auto *batch = const_cast<uint32_t *>(sub.batch);
	memcpy(batch, out.batch, out.words * 4);
	memcpy(sub.record, out.relocs, out.relocWords * 4);
	at<uint32_t *>(c, 0x150) = batch + out.words;
	at<int32_t>(c, 0x158) += static_cast<int32_t>(grow * 4);
	at<int32_t>(c, 0x15c) -= static_cast<int32_t>(grow * 4);
	if (hevcEncodeRun()) batch[6] = 0x00404e47;
}

extern uint32_t *avcImageBatch;
// H.264 VDEnc encode batch -> Gen12 (avcenc_gen12.hpp), rewritten in the
// command buffer like the HEVC one. /Users/Shared/nyva-avcenc-dry: converted
// and saved, left unmarked (the kext ends it).
void avcEncodeToGen12(void *cmd, const Submission &sub) {
	static std::mutex lock;
	static NyvaAvcEnc::Output out;
	static int saved, logs;
	static const bool dry = access("/Users/Shared/nyva-avcenc-dry", F_OK) == 0;
	std::lock_guard<std::mutex> guard(lock);
	auto *c = static_cast<uint8_t *>(cmd);
	static const bool experiment = [] {
		if (FILE *f = fopen("/Users/Shared/nyva-avcexp", "r")) {
			if (fscanf(f, "%u", &NyvaAvcEnc::experiment) != 1) NyvaAvcEnc::experiment = 0;
			fclose(f);
			syslog(LOG_NOTICE, "nyva: H.264 encode experiment %#x", NyvaAvcEnc::experiment);
		}
		return true;
	}();
	(void)experiment;
	const bool ok = NyvaAvcEnc::convert(sub.batch, sub.words, sub.record, sub.length, out);
	const long grow = ok ? static_cast<long>(out.words) - sub.words : 0;
	const bool fits = ok && at<uint32_t *>(c, 0x148) == sub.batch && at<int32_t>(c, 0x15c) >= grow * 4 &&
		at<int32_t>(c, 0x158) == static_cast<int32_t>(sub.words * 4);
	if (logs++ < 64) {
		const uint32_t *slice = std::find(sub.batch, sub.batchEnd, 0x71030009U);
		syslog(LOG_NOTICE, "nyva: H.264 encode batch %u -> %zu dwords (%s), slice type %u qp %u, remaining %d: %s", sub.words, out.words, out.reason,
		       slice + 3 < sub.batchEnd ? slice[1] & 0xf : 99, slice + 3 < sub.batchEnd ? slice[3] >> 16 & 0x3f : 99,
		       at<int32_t>(c, 0x15c), fits ? (dry ? "converted, dropped" : "run") : "dropped");
	}
	if (!fits) return;
	// Dry: only the copy is saved; the batch stays Gen11 and the kext ends it.
	if (dry) {
		if (saved < 6) {
			saved++;
			saveWords("avcenc", saved, out.batch, static_cast<uint32_t>(out.words));
			saveWords("avcencrec", saved, out.relocs, static_cast<uint32_t>(out.relocWords));
			if (avcImageBatch) saveWords("avcenc2nd", saved, avcImageBatch, 256);
		}
		return;
	}
	static const bool save = access("/Users/Shared/nyva-enc-save", F_OK) == 0;
	if (save && saved < 16) {
		saved++;
		saveWords("avcrun", saved, out.batch, static_cast<uint32_t>(out.words));
		saveWords("avcrunrec", saved, out.relocs, static_cast<uint32_t>(out.relocWords));
		saveWords("avcrunin", saved, sub.batch, sub.words);
		saveWords("avcruninrec", saved, sub.record, sub.length);
		if (avcImageBatch) saveWords("avcrun2nd", saved, avcImageBatch, 1024);
	}
	auto *batch = const_cast<uint32_t *>(sub.batch);
	memcpy(batch, out.batch, out.words * 4);
	memcpy(sub.record, out.relocs, out.relocWords * 4);
	at<uint32_t *>(c, 0x150) = batch + out.words;
	at<int32_t>(c, 0x158) += static_cast<int32_t>(grow * 4);
	at<int32_t>(c, 0x15c) -= static_cast<int32_t>(grow * 4);
	batch[6] = 0x00404e47;
}

long iclSubmit(void *os, void *cmd, void *a2, void *a3, void *a4, void *a5) {
	Submission sub {};
	if (hevcEncoderClient()) {
		auto *o = static_cast<uint8_t *>(os);
		if (at<Lock>(o, 0x220) != encLock) {
			if (!iclLock) iclLock = at<Lock>(o, 0x220), iclUnlock = at<Unlock>(o, 0x228);
			at<Lock>(o, 0x220) = encLock;
			at<Unlock>(o, 0x228) = encUnlock;
		}
		if (findSubmission(os, cmd, sub) && sub.words && sub.record &&
		    std::find(sub.batch, sub.batchEnd, 0x73800005U) != sub.batchEnd)
			hevcEncodeToGen12(cmd, sub);
			syncRecordCursor(sub);
		return iclSubmitOriginal(os, cmd, a2, a3, a4, a5);
	}
	static const bool dump = access("/Users/Shared/nyva-vp9-dump", F_OK) == 0;
	static int dumps, logs;
	findSubmission(os, cmd, sub);
	static const bool encSave = access("/Users/Shared/nyva-enc-save", F_OK) == 0;
	static int encSaved, smallLogged;
	if (encSave && sub.words && sub.words <= 16 && smallLogged < 8) {
		logWords("small batch", ++smallLogged, sub.batch, sub.words);
		if (sub.record) logWords("small record", smallLogged, sub.record, sub.length);
	}
	if (encSave && sub.words > 16 && encSaved < 12) {
		encSaved++;
		saveWords("iclbatch", encSaved, sub.batch, sub.words);
		if (sub.record) saveWords("iclrecord", encSaved, sub.record, sub.length);
	}
	if (iclMain() && sub.words && sub.record && std::find(sub.batch, sub.batchEnd, 0x70800000U) != sub.batchEnd) {
		avcEncodeToGen12(cmd, sub);
		syncRecordCursor(sub);
		return iclSubmitOriginal(os, cmd, a2, a3, a4, a5);
	}
	if (sub.words && std::find(sub.batch, sub.batchEnd, 0x70000003U) != sub.batchEnd) {
		avcDecodeToGen12(sub);
		syncRecordCursor(sub);
		return iclSubmitOriginal(os, cmd, a2, a3, a4, a5);
	}
	if (iclMain() && sub.words && std::find(sub.batch, sub.batchEnd, 0x73800005U) != sub.batchEnd &&
	    std::find(sub.batch, sub.batchEnd, 0x73b0000aU) == sub.batchEnd) {
		hevcDecodeToGen12(sub);
		syncRecordCursor(sub);
		return iclSubmitOriginal(os, cmd, a2, a3, a4, a5);
	}
	// Only HCP (VP9) batches go on; anything else stays Gen11 and the kext ends it.
	if (sub.words && std::find(sub.batch, sub.batchEnd, 0x73800005U) != sub.batchEnd) {
		const bool safe = iclToGen12(sub);
		syncRecordCursor(sub);
		if (dump && sub.words > 16 && dumps++ < 3) {
			logWords("vp9 batch", dumps, sub.batch, sub.words);
			if (sub.record) logWords("vp9 record", dumps, sub.record, sub.length);
		}
		// Unmarked HCP batches end at their first dword in the kext.
		const bool mark = !dump && safe;
		if (mark) const_cast<uint32_t *>(sub.batch)[6] = 0x00404e47;
		if (logs++ < 4) {
			syslog(LOG_NOTICE, "nyva: VP9 batch %u dwords, %s: %s", sub.words, safe ? "converted" : "not converted", mark ? "run" : "dropped");
		}
		static const bool save = access("/Users/Shared/nyva-hcp-save", F_OK) == 0;
		static int saved;
		if (save && sub.words > 16 && saved < 6) {
			saved++;
			saveWords("hcpbatch", saved, sub.batch, sub.words);
			if (sub.record) saveWords("hcprecord", saved, sub.record, sub.length);
		}
	}
	return iclSubmitOriginal(os, cmd, a2, a3, a4, a5);
}

// Bring-up trace (/Users/Shared/nyva-bb-trace): methods that write into a
// second-level batch (no command buffer): MHW_BATCH_BUFFER guess iCurrent
// +0x154, pData +0x160.
}
extern "C" __attribute__((used)) void nyvaTraceBatch(const char *what, int slot, void *buffer, void *batch) {
	static const bool trace = access("/Users/Shared/nyva-bb-trace", F_OK) == 0;
	static int logs;
	if (!trace || buffer || !batch || logs >= 40) return;
	logs++;
	auto *b = static_cast<uint8_t *>(batch);
	auto *data = *reinterpret_cast<uint32_t **>(b + 0x160);
	const int current = *reinterpret_cast<int32_t *>(b + 0x154);
	syslog(LOG_NOTICE, "nyva: %s slot %d writes batch %p: %08x %08x %08x %08x %08x %08x data %p current %d", what, slot, batch,
	       *reinterpret_cast<uint32_t *>(b + 0x148), *reinterpret_cast<uint32_t *>(b + 0x14c), *reinterpret_cast<uint32_t *>(b + 0x150),
	       *reinterpret_cast<uint32_t *>(b + 0x154), *reinterpret_cast<uint32_t *>(b + 0x158), *reinterpret_cast<uint32_t *>(b + 0x15c),
	       data, current);
}
namespace {
Any vdencTraceOriginal[2][24];
template <int V, int I> long vdencTrace(void *self, void *a, void *b, void *c, void *d, void *e) {
	auto *batch = static_cast<uint8_t *>(b);
	uint32_t *at = nullptr;
	if (!a && batch && *reinterpret_cast<uint32_t **>(batch + 0x160))
		at = *reinterpret_cast<uint32_t **>(batch + 0x160) + *reinterpret_cast<int32_t *>(batch + 0x154) / 4;
	nyvaTraceBatch(V ? "VDEnc ext" : "VDEnc", I, a, b);
	const long result = vdencTraceOriginal[V][I](self, a, b, c, d, e);
	static int logs;
	if (at && logs++ < 40) syslog(LOG_NOTICE, "nyva: VDEnc%s slot %d wrote %08x %08x", V ? " ext" : "", I, at[0], at[1]);
	static int saved;
	if (at && at[0] == 0x70850021 && saved < 4) saveWords("iclimg", ++saved, *reinterpret_cast<uint32_t **>(batch + 0x160), 21 + 35);
	return result;
}
template <int V, int... I> void vdencTraceAll(uintptr_t vtable, std::integer_sequence<int, I...>) {
	((I >= 2 ? (void)replacePointer<Any>(vtable + I * 8, vdencTrace<V, I>, vdencTraceOriginal[V][I], iclBase) : (void)0), ...);
}

// The OS interface's submit (+0x2d0) is the driver's own Mos function.
void hookSubmit(uint8_t *os) {
	if (os && at<Submit>(os, 0x2d0) != iclSubmit && reinterpret_cast<uintptr_t>(at<Submit>(os, 0x2d0)) - iclBase < 0x232000) {
		if (!iclSubmitOriginal) iclSubmitOriginal = at<Submit>(os, 0x2d0);
		if (at<Submit>(os, 0x2d0) == iclSubmitOriginal) at<Submit>(os, 0x2d0) = iclSubmit;
	}
}

// Append Gen12 dwords to the command the driver just wrote (DW0 length +n),
// before the MFX_WAIT that may follow it.
long appendGen12Words(void *self, uint8_t *buffer, uint32_t header, const uint32_t *words, uint32_t n) {
	if (!buffer) return 0;
	hookSubmit(at<uint8_t *>(static_cast<uint8_t *>(self), 8));
	const uint32_t length = (header & 0xfff) + 2;
	auto *end = at<uint32_t *>(buffer, 0x150);
	const bool wait = end[-1] == 0x68000100;
	uint32_t *command = end - wait - length;
	if (command[0] != header || n > 4) return 0;
	const uint32_t tail[5] = {0, 0, 0, 0, 0};
	const int result = iclAdd(buffer, tail, n * 4);
	if (result) return result;
	command[0] = header + n;
	memcpy(command + length, words, n * 4);
	if (wait) command[length + n] = 0x68000100;
	return 0;
}
long appendGen12Dword(void *self, uint8_t *buffer, uint32_t header) {
	const uint32_t zero = 0;
	return appendGen12Words(self, buffer, header, &zero, 1);
}
// HEVC decode (ICL main): HCP_PIC_STATE gains DW38..40 (SCC and encoder
// fields, 0), HCP_SLICE_STATE DW11 (the original slice start, the slice start
// when no tile splits it) and DW12 (SCC, 0).
HcpCommand iclDecodePic, iclDecodeSlice;
long hcpDecodePicGen12(void *self, uint8_t *buffer, void *params) {
	const long result = iclDecodePic(self, buffer, params);
	const uint32_t extra[3] = {};
	return result ? result : appendGen12Words(self, buffer, 0x73900024, extra, 3);
}
long hcpDecodeSliceGen12(void *self, uint8_t *buffer, void *params) {
	uint32_t *slice = buffer ? at<uint32_t *>(buffer, 0x150) : nullptr;
	const long result = iclDecodeSlice(self, buffer, params);
	if (result || !slice || slice[0] != 0x73940009) return result;
	const uint32_t extra[2] = {slice[1] & 0x03ff03ff, 0};
	return appendGen12Words(self, buffer, 0x73940009, extra, 2);
}
// Gen12 wraps the HCP pipeline in VD_CONTROL_STATE: initialization before
// PIPE_MODE_SELECT, memory implicit flush after the BSD object.
long hcpPipeModeGen12(void *self, uint8_t *buffer, void *params) {
	const uint32_t init[3] = {0x738a0001, 1, 0};
	if (buffer && iclAdd(buffer, init, sizeof(init))) return 1;
	const long result = iclPipeMode(self, buffer, params);
	return result ? result : appendGen12Dword(self, buffer, 0x73800004);
}
long bsdFlush(long result, uint8_t *buffer) {
	const uint32_t flush[3] = {0x738a0001, 0, 4};
	return result || !buffer ? result : iclAdd(buffer, flush, sizeof(flush));
}
long hcpBsdGen12(void *self, uint8_t *buffer, void *params) { return bsdFlush(iclBsd(self, buffer, params), buffer); }
long hcpVp9BsdGen12(void *self, uint8_t *buffer, void *params) { return bsdFlush(iclVp9Bsd(self, buffer, params), buffer); }
// HEVC decode on Gen12 reads its references through HCP_SURFACE_STATE surface
// ID 5 (HEVC reference pictures), which Gen11 does not have: the ICL driver
// writes only the decoded picture's (ID 0), and the references came from an
// unprogrammed state (vcs0 hang). Write ID 5 with the same parameters, as the
// Gen12 driver does ("let ref always use the same state as decode").
// MHW_VDBOX_SURFACE_PARAMS: Mode +0, ucSurfaceStateId +0x12.
constexpr uint32_t modeHevcDecode = 8; // Apple's CODECHAL mode numbering (VP9 is 12)
long hcpSurfaceGen12(void *self, uint8_t *buffer, void *params) {
	auto *p = static_cast<uint8_t *>(params);
	static int logs;
	if (p && logs++ < 6) syslog(LOG_NOTICE, "nyva: ICL HCP surface mode %u id %u", at<uint32_t>(p, 0), p[0x12]);
	long result = iclSurface(self, buffer, params);
	if (!result) result = appendGen12Dword(self, buffer, 0x73810002);
	if (result || !p || !iclMain() || hevcEncoderClient() || at<uint32_t>(p, 0) != modeHevcDecode || p[0x12]) return result;
	p[0x12] = 5;
	result = iclSurface(self, buffer, params);
	if (!result) result = appendGen12Dword(self, buffer, 0x73810002);
	p[0x12] = 0;
	return result;
}

} // namespace

// H.264 (MFX) sessions build no HCP command: every MhwVdboxMfxInterfaceG11
// method (vtable 0x792428, slots 2..53) passes through a thunk that hooks the
// submit of its OS interface (object +8) before jumping to the original. The
// thunks keep every register, so any signature passes through.
extern "C" {
uintptr_t nyvaMfxOriginal[54];
__attribute__((used)) void nyvaMfxSeen(void *self, void *buffer, void *batch, int slot) {
	hookSubmit(*reinterpret_cast<uint8_t **>(static_cast<uint8_t *>(self) + 8));
	nyvaTraceBatch("MFX", slot, buffer, batch);
}
}
#define NYVA_THUNK(i)                                                                                                      \
	asm(".text\n.p2align 4\n_nyvaMfxThunk" #i ":\n"                                                                        \
	    "push %rdi\npush %rsi\npush %rdx\npush %rcx\npush %r8\npush %r9\npush %rax\n"                                     \
	    "mov $" #i ", %ecx\ncall _nyvaMfxSeen\n"                                                                          \
	    "pop %rax\npop %r9\npop %r8\npop %rcx\npop %rdx\npop %rsi\npop %rdi\n"                                            \
	    "jmp *(_nyvaMfxOriginal+" #i "*8)(%rip)\n");                                                                       \
	extern "C" void nyvaMfxThunk##i();
NYVA_THUNK(2) NYVA_THUNK(3) NYVA_THUNK(4) NYVA_THUNK(5) NYVA_THUNK(6) NYVA_THUNK(7) NYVA_THUNK(8) NYVA_THUNK(9)
NYVA_THUNK(10) NYVA_THUNK(11) NYVA_THUNK(12) NYVA_THUNK(13) NYVA_THUNK(14) NYVA_THUNK(15) NYVA_THUNK(16) NYVA_THUNK(17)
NYVA_THUNK(18) NYVA_THUNK(19) NYVA_THUNK(20) NYVA_THUNK(21) NYVA_THUNK(22) NYVA_THUNK(23) NYVA_THUNK(24) NYVA_THUNK(25)
NYVA_THUNK(26) NYVA_THUNK(27) NYVA_THUNK(28) NYVA_THUNK(29) NYVA_THUNK(30) NYVA_THUNK(31) NYVA_THUNK(32) NYVA_THUNK(33)
NYVA_THUNK(34) NYVA_THUNK(35) NYVA_THUNK(36) NYVA_THUNK(37) NYVA_THUNK(38) NYVA_THUNK(39) NYVA_THUNK(40) NYVA_THUNK(41)
NYVA_THUNK(42) NYVA_THUNK(43) NYVA_THUNK(44) NYVA_THUNK(45) NYVA_THUNK(46) NYVA_THUNK(47) NYVA_THUNK(48) NYVA_THUNK(49)
NYVA_THUNK(50) NYVA_THUNK(51) NYVA_THUNK(52) NYVA_THUNK(53)
namespace {
void (*const mfxThunks[54])() = {nullptr, nullptr, nyvaMfxThunk2, nyvaMfxThunk3, nyvaMfxThunk4, nyvaMfxThunk5, nyvaMfxThunk6,
	nyvaMfxThunk7, nyvaMfxThunk8, nyvaMfxThunk9, nyvaMfxThunk10, nyvaMfxThunk11, nyvaMfxThunk12, nyvaMfxThunk13, nyvaMfxThunk14,
	nyvaMfxThunk15, nyvaMfxThunk16, nyvaMfxThunk17, nyvaMfxThunk18, nyvaMfxThunk19, nyvaMfxThunk20, nyvaMfxThunk21, nyvaMfxThunk22,
	nyvaMfxThunk23, nyvaMfxThunk24, nyvaMfxThunk25, nyvaMfxThunk26, nyvaMfxThunk27, nyvaMfxThunk28, nyvaMfxThunk29, nyvaMfxThunk30,
	nyvaMfxThunk31, nyvaMfxThunk32, nyvaMfxThunk33, nyvaMfxThunk34, nyvaMfxThunk35, nyvaMfxThunk36, nyvaMfxThunk37, nyvaMfxThunk38,
	nyvaMfxThunk39, nyvaMfxThunk40, nyvaMfxThunk41, nyvaMfxThunk42, nyvaMfxThunk43, nyvaMfxThunk44, nyvaMfxThunk45, nyvaMfxThunk46,
	nyvaMfxThunk47, nyvaMfxThunk48, nyvaMfxThunk49, nyvaMfxThunk50, nyvaMfxThunk51, nyvaMfxThunk52, nyvaMfxThunk53};
constexpr uintptr_t iclMfxVtable = 0x792428;
// Slot 17, AddMfxAvcImgCmd(cmd buffer, batch buffer, params): the encoder
// writes MFX_AVC_IMG_STATE into its second-level batch (MHW_BATCH_BUFFER:
// iCurrent +0x154, pData +0x160). Gen12 takes InterMbMaxSz 0xfff (DW6), as the
// Gen12 driver programs it; the slice statistics (DW11 bit 31) and extended
// rho-domain statistics (DW17) stream-outs stay off, as on the Gen12 path.
uint32_t *avcImageBatch; // the second-level batch's CPU mapping (bring-up dumps)
long mfxAvcImageGen12(void *self, uint8_t *buffer, uint8_t *batch, void *params) {
	nyvaMfxSeen(self, buffer, batch, 17);
	uint32_t *image = nullptr;
	if (buffer) image = at<uint32_t *>(buffer, 0x150);
	else if (batch && at<uint32_t *>(batch, 0x160)) image = at<uint32_t *>(batch, 0x160) + at<int32_t>(batch, 0x154) / 4;
	if (batch) avcImageBatch = at<uint32_t *>(batch, 0x160);
	const long result = reinterpret_cast<long (*)(void *, uint8_t *, uint8_t *, void *)>(nyvaMfxOriginal[17])(self, buffer, batch, params);
	if (!result && image && image[0] == 0x71000013 && iclMain()) {
		image[6] = (image[6] & 0xffff) | 0x0fff0000;
		image[11] &= ~(1U << 31);
		image[17] = 0;
	}
	return result;
}
bool hookMfx() {
	auto *vtable = reinterpret_cast<uintptr_t *>(iclBase + iclMfxVtable);
	// Slot 2 of the 25G332/25G342 build.
	if (vtable[2] != iclBase + 0x1adab0) return false;
	const long page = getpagesize();
	for (uintptr_t start = reinterpret_cast<uintptr_t>(vtable + 2) & ~(page - 1); start < reinterpret_cast<uintptr_t>(vtable + 54); start += page)
		if (mprotect(reinterpret_cast<void *>(start), page, PROT_READ | PROT_WRITE)) return false;
	for (int i = 2; i < 54; i++) {
		nyvaMfxOriginal[i] = vtable[i];
		vtable[i] = reinterpret_cast<uintptr_t>(mfxThunks[i]);
	}
	vtable[17] = reinterpret_cast<uintptr_t>(mfxAvcImageGen12);
	return true;
}

// The ICL driver accepts only ICL device ids from its hw-caps query
// (IOConnectCallStructMethod selector 0xb, id at dword 2); its import slot
// for that call goes through here.
using StructMethod = int (*)(unsigned, uint32_t, const void *, size_t, void *, size_t *);
StructMethod iclStructMethod;
int iclHwCaps(unsigned connection, uint32_t selector, const void *in, size_t inSize, void *out, size_t *outSize) {
	const int result = iclStructMethod(connection, selector, in, inSize, out, outSize);
	if (!result && selector == 0xb && out && outSize && *outSize >= 12 && static_cast<uint32_t *>(out)[2] == 0x9a408086)
		static_cast<uint32_t *>(out)[2] = 0x8a528086;
	return result;
}

bool loadIcl() {
	void *icl = dlopen(iclPath, RTLD_NOW | RTLD_LOCAL);
	iclCreate = icl ? reinterpret_cast<Create>(dlsym(icl, "AVD_CreateAVDAccelerator")) : nullptr;
	iclDestroy = icl ? reinterpret_cast<Destroy>(dlsym(icl, "AVD_DestroyAVDAccelerator")) : nullptr;
	Dl_info info {};
	if (!iclCreate || !iclDestroy || !dladdr(reinterpret_cast<void *>(iclCreate), &info)) return false;
	iclBase = reinterpret_cast<uintptr_t>(info.dli_fbase);
	auto *vtable = reinterpret_cast<uintptr_t *>(iclBase + iclHcpVtable);
	if (vtable[0x78 / 8] != iclBase + 0x19bd50 || vtable[0x80 / 8] != iclBase + 0x19c050 || vtable[0xe0 / 8] != iclBase + 0x1a1210 ||
		vtable[0xe8 / 8] != iclBase + 0x169fc0 ||
		*reinterpret_cast<void **>(iclBase + iclStructMethodSlot) != dlsym(RTLD_DEFAULT, "IOConnectCallStructMethod")) {
		syslog(LOG_ERR, "nyva: ICL VA driver build not tested, VP9 off");
		return false;
	}
	return replacePointer<StructMethod>(iclStructMethodSlot, iclHwCaps, iclStructMethod, iclBase) &&
		replacePointer<HcpCommand>(iclHcpVtable + 0x78, hcpPipeModeGen12, iclPipeMode, iclBase) &&
		replacePointer<HcpCommand>(iclHcpVtable + 0xe0, hcpBsdGen12, iclBsd, iclBase) &&
		replacePointer<HcpCommand>(iclHcpVtable + 0xe8, hcpVp9BsdGen12, iclVp9Bsd, iclBase) &&
		replacePointer<HcpCommand>(iclHcpVtable + 0x80, hcpSurfaceGen12, iclSurface, iclBase);
}

template <int I> long forward(void *self, void *a, void *b, void *c, void *d, void *e) {
	static const bool trace = access("/Users/Shared/nyva-vp9-dump", F_OK) == 0;
	void *icl = nullptr;
	bool twin = false;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = sessions.find(self);
		twin = it != sessions.end();
		if (twin && it->second.vp9) {
			icl = it->second.icl;
			vp9Session = &it->second;
		}
	}
	const long result = icl ? iclFn[I](icl, a, b, c, d, e) : tglFn[I](self, a, b, c, d, e);
	vp9Session = nullptr;
	if (trace && twin) syslog(LOG_NOTICE, "nyva: %s fn%d(%p, %p, %p) = %#lx", icl ? "ICL" : "TGL", I, a, b, c, result);
	else if (icl && result) syslog(LOG_ERR, "nyva: ICL fn%d returned %#lx", I, result);
	return result;
}
template <int... I> void forwardAll(uint8_t *table, std::integer_sequence<int, I...>) {
	((*reinterpret_cast<void **>(table + 8 + I * 8) = reinterpret_cast<void *>(forward<I>)), ...);
}

// fn0's input is {u32 index, accelerator table}; the session keeps the table
// and reaches the accelerator description through it.
long createSession(void *out, void *input, void *b, void *c, void *d, void *e) {
	const long result = tglFn[0](out, input, b, c, d, e);
	if (result || !*static_cast<void **>(out) || !input) return result;
	struct Input { uint32_t index; void *accelerator; } twinInput = *static_cast<Input *>(input);
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = twins.find(twinInput.accelerator);
		if (it == twins.end()) return result;
		twinInput.accelerator = it->second;
	}
	void *icl = nullptr;
	const long iclResult = iclFn[0](&icl, &twinInput, b, c, d, e);
	if (iclResult || !icl) {
		syslog(LOG_ERR, "nyva: ICL session failed %ld", iclResult);
		return result;
	}
	std::lock_guard<std::mutex> guard(lock);
	sessions[*static_cast<void **>(out)] = {icl};
	return result;
}

long allocatePool(void *self, void *input, void *b, void *c, void *d, void *e) {
	const long result = tglFn[5](self, input, b, c, d, e);
	auto *in = static_cast<uint8_t *>(input);
	if (result || !in || at<uint32_t>(in, 0) || at<uint32_t>(in, 0x14) != 1 || !at<void **>(in, 0x18)) return result;
	std::lock_guard<std::mutex> guard(lock);
	auto it = sessions.find(self);
	if (it != sessions.end()) {
		memcpy(it->second.pool, in, sizeof(it->second.pool));
		it->second.tglBuffer = at<void **>(in, 0x18)[0];
	}
	return result;
}

long destroySession(void *self, void *a, void *b, void *c, void *d, void *e) {
	Session session {};
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = sessions.find(self);
		if (it != sessions.end()) {
			session = it->second;
			sessions.erase(it);
		}
	}
	long result = tglFn[1](self, a, b, c, d, e);
	if (session.icl) {
		if (session.vp9) at<void *>(static_cast<uint8_t *>(session.icl), 0x90) = nullptr; // the TGL pool's memory
		const long iclResult = iclFn[1](session.icl, a, b, c, d, e);
		if (session.vp9) result = iclResult;
	}
	return result;
}

// fn6 frees a pool (type 0: bitstream). The twin's bitstream pool frees only
// its resource; the memory is the TGL pool's, freed with it.
long freePool(void *self, void *type, void *b, void *c, void *d, void *e) {
	void *icl = nullptr;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = sessions.find(self);
		if (it != sessions.end() && it->second.vp9) icl = it->second.icl;
	}
	if (!icl) return tglFn[6](self, type, b, c, d, e);
	const bool bitstream = !static_cast<uint32_t>(reinterpret_cast<uintptr_t>(type));
	if (bitstream) at<void *>(static_cast<uint8_t *>(icl), 0x90) = nullptr;
	const long result = iclFn[6](icl, type, b, c, d, e);
	if (bitstream) tglFn[6](self, type, b, c, d, e);
	return result;
}

// fn2 creates the session's accelerators from AppleGVA's requests ({count,
// list}; request: type +0, value +8, next +0x38).
long createAccelerators(void *self, void *requests, void *b, void *c, void *d, void *e) {
	bool vp9 = false;
	auto *list = requests ? *static_cast<uint8_t **>(requests) : nullptr;
	for (uint32_t i = 0; list && i < at<uint32_t>(list, 0); i++)
		for (auto *r = at<uint8_t **>(list, 8)[i]; r; r = at<uint8_t *>(r, 0x38))
			vp9 |= at<uint32_t>(r, 0) == 1 && at<uint64_t>(r, 8) == 0x1000;
	Session *session = nullptr;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = sessions.find(self);
		if (vp9 && it != sessions.end() && it->second.tglBuffer) session = &it->second;
	}
	if (!session) return tglFn[2](self, requests, b, c, d, e);
	// The twin's bitstream pool (session +0x80, entries {client memory,
	// resource, client shared, shared}) as fn5 builds it.
	auto *pool = static_cast<uint8_t *>(session->icl) + 0x80;
	reinterpret_cast<int (*)(uint8_t *)>(iclBase + iclPoolInit)(pool);
	at<uint32_t>(pool, 4) = 1;
	at<uint32_t>(pool, 8) = static_cast<uint32_t>(round_page(at<uint32_t>(session->pool, 8)));
	// One entry wrapping the TGL pool's client memory in an ICL resource: the
	// pictures name the bitstream by its client memory.
	at<void *>(pool, 0x10) = session->tglBuffer;
	const int result = reinterpret_cast<int (*)(void *, uint8_t *, uint32_t)>(iclBase + iclPoolWrap)(at<void *>(static_cast<uint8_t *>(session->icl), 0x38),
	                                                                                                pool + 0x10, at<uint32_t>(pool, 8));
	if (result) {
		syslog(LOG_ERR, "nyva: ICL bitstream pool failed %d", result);
		return result;
	}
	at<uint32_t>(pool, 0xc) = 1;
	{
		std::lock_guard<std::mutex> guard(lock);
		session->vp9 = true;
	}
	syslog(LOG_NOTICE, "nyva: VP9 session on the ICL VA driver");
	return iclFn[2](session->icl, requests, b, c, d, e);
}

bool load() {
	static std::once_flag once;
	std::call_once(once, [] {
		if (!appleGvaTested()) return;
		// The patched driver sits next to this image.
		Dl_info self {};
		char path[1024];
		if (!dladdr(reinterpret_cast<void *>(&AVD_CreateAVDAccelerator), &self) || !self.dli_fname) return;
		strlcpy(path, self.dli_fname, sizeof(path));
		if (auto *slash = strrchr(path, '/')) slash[1] = 0;
		strlcat(path, "AppleIntelTGLGraphicsVADriver", sizeof(path));
		void *driver = dlopen(path, RTLD_NOW | RTLD_LOCAL);
		if (!driver) {
			syslog(LOG_ERR, "nyva: %s", dlerror());
			return;
		}
		driverCreate = reinterpret_cast<Create>(dlsym(driver, "AVD_CreateAVDAccelerator"));
		driverDestroy = reinterpret_cast<Destroy>(dlsym(driver, "AVD_DestroyAVDAccelerator"));
		Dl_info info {};
		if (driverCreate && dladdr(reinterpret_cast<void *>(driverCreate), &info))
			driverBase = reinterpret_cast<uintptr_t>(info.dli_fbase);
		if (driverBase) {
			if (auto *contents = strstr(path, "/Contents/MacOS/")) *contents = 0;
			replaceKernels(path);
			userVdenc = true;
			driverSubmit = reinterpret_cast<Submit>(driverBase + 0x2c13f);
			Submit unused = nullptr;
			if (!replacePointer<Submit>(0x75f000, submitDecode, unused))
				syslog(LOG_ERR, "nyva: cannot hook the codechal submit");
			HcpSurface second = nullptr;
			if (!replacePointer<HcpSurface>(0x759898, hcpSurface, driverHcpSurface) ||
			    !replacePointer<HcpSurface>(0x75a3e0, hcpSurface, second))
				syslog(LOG_ERR, "nyva: cannot hook the HEVC surface state");
			HcpSlice secondSlice = nullptr;
			if (!replacePointer<HcpSlice>(0x7598f0, hcpSlice, driverHcpSlice) ||
			    !replacePointer<HcpSlice>(0x75a438, hcpSlice, secondSlice))
				syslog(LOG_ERR, "nyva: cannot hook the HEVC slice state");
			if (!replacePointer<EncodeFrame>(0x754a90, encodeFrame, driverEncodeFrameCall) ||
			    !replacePointer<FinishFence>(0x7600d0, finishFence, driverFinishFence) ||
			    !replacePointer<BuildBatch>(0x754ac8, buildBatch, driverBuildBatch) ||
			    !replacePointer<SizeFrame>(0x754a98, sizeFrame, driverSizeFrame))
				syslog(LOG_ERR, "nyva: cannot hook the encoder status read");
		}
	});
	return driverCreate && driverDestroy;
}
// HEVC encode: the TGL driver has no HEVC encoder, AppleGVAHEVCEncoder asks
// for the ICL one (Gen11), so its process gets the ICL driver itself.
bool hevcEncoderClient() {
	static const bool client = [] {
		for (uint32_t i = 0; i < _dyld_image_count(); i++)
			if (const char *name = _dyld_get_image_name(i); name && strstr(name, "/AppleGVAHEVCEncoder.bundle/")) return true;
		return false;
	}();
	return client;
}

// Dump mode (hevcEncodeRun): no command of the HEVC encoder reaches the GPU;
// its data buffers go to the kernel empty, which only rotates them.
using SetUsedBytes = int (*)(void *, uint32_t, uint32_t);
using SubmitBuffers = int (*)(void *, uint32_t, void *, void *);
constexpr uintptr_t iclSetUsedSlot = 0x78a0b0, iclSubmitSlot = 0x78a0b8;
SetUsedBytes iclSetUsed;
SubmitBuffers iclSubmitBuffers;
uint32_t encUsed[8];
int encSetUsed(void *context, uint32_t kind, uint32_t bytes) {
	if (kind < 8) encUsed[kind] = bytes;
	return iclSetUsed(context, kind, bytes);
}
int encSubmit(void *context, uint32_t a, void *b, void *c) {
	if (hevcEncodeRun()) return iclSubmitBuffers(context, a, b, c);
	for (uint32_t kind = 0; kind < 8; kind++)
		if (encUsed[kind]) iclSetUsed(context, kind, 0);
	memset(encUsed, 0, sizeof(encUsed));
	return iclSubmitBuffers(context, a, b, c);
}
// Apple's ICL wrapper asks the codec factory (vtable slot 0x790368, CodecHal
// settings {u32 codecFunction, u32 mode}) for ENC_PAK (8): the Gen11
// EU-kernel encoder. VDEnc (ENC_VDENC_PAK, 0x20) is fixed-function and the one
// a Gen12 port can carry.
constexpr uintptr_t iclFactorySlot = 0x790368, iclFactory = 0x1583c0;
using Factory = long (*)(void *, uint32_t *, void *, void *, void *);
Factory iclFactoryOriginal;
long encFactory(void *self, uint32_t *settings, void *a, void *b, void *c) {
	static int logs;
	if (settings && logs++ < 8) syslog(LOG_NOTICE, "nyva: codec factory function %#x mode %#x", settings[0], settings[1]);
	// H.264 (mode 0x10) in ICL main: VDEnc as well.
	if (settings && settings[1] == 0x10 && settings[0] == 8 && iclMain() && !hevcEncoderClient()) {
		settings[0] = 0x20;
		syslog(LOG_NOTICE, "nyva: H.264 encoder: VDEnc");
	}
	if (settings && settings[1] == 0x16 && settings[0] == 8) {
		settings[0] = 0x20;
		syslog(LOG_NOTICE, "nyva: HEVC encoder: VDEnc");
	}
	return iclFactoryOriginal(self, settings, a, b, c);
}
// Apple added the plugin's frame-done callback (encode params +0xac8, copied to
// encoder +0x588 => +0x1050) only to the end of CodechalEncHevcStateG11's slot 73
// (0x140380). The VDEnc class's slot 73 (0x148510) never calls it, so the plugin's
// waitForIntelENCLastSubmissionCompletion times out on every frame. Call it there.
constexpr uintptr_t iclVdencSlot73 = 0x78fe40 + 73 * 8, iclVdencExecute = 0x148510, iclFrameDone = 0x1050;
using Execute = int (*)(void *);
Execute iclVdencExecuteOriginal;
int encVdencExecute(void *encoder) {
	const int result = iclVdencExecuteOriginal(encoder);
	if (!result)
		if (auto done = at<void (*)()>(static_cast<uint8_t *>(encoder), iclFrameDone)) done();
	return result;
}
// CodechalVdencHevcStateG11::ValidateRefFrameData (slot 72) clamps the reference
// counts, then rejects slices whose L0 and L1 differ (random access B frames):
// Gen11 VDEnc has no backward references, Gen12's does. Keep the clamping.
constexpr uintptr_t iclVdencSlot72 = 0x78fe40 + 72 * 8, iclValidateRefs = 0xec850;
using ValidateRefs = int (*)(void *, void *);
ValidateRefs iclValidateRefsOriginal;
// Random access: one reference per list (hevcenc_gen12.hpp places them in VDEnc
// slots 0 and 1; Gen12 takes one backward reference).
int encValidateRefs(void *encoder, void *slice) {
	const int result = iclValidateRefsOriginal(encoder, slice);
	if (result != 2 || !slice) return result;
	at<uint8_t>(static_cast<uint8_t *>(slice), 0x170) = 0; // num_ref_idx_l0_active_minus1
	at<uint8_t>(static_cast<uint8_t *>(slice), 0x171) = 0; // num_ref_idx_l1_active_minus1
	return 0;
}
// AppleGVAHEVCEncoder asks Intel drivers for 32x32 CTBs: the requested size (session
// storage +0x4778) defaults to 32 at each encodeFrame (plugin class slot
// 0x33950) when 0, and every CTB count follows it. Ask for 64 first.
struct Time { int64_t value; int32_t scale; uint32_t flags; int64_t epoch; };
using EncodeFrame2 = int (*)(void *, void *, void *, Time, Time, void *, uint32_t *);
constexpr uintptr_t pluginEncodeFrameSlot = 0x33950, pluginEncodeFrame = 0x5c08, pluginRequestedCtb = 0x4778;
EncodeFrame2 pluginEncode;
int encEncodeFrame(void *encoder, void *token, void *image, Time pts, Time duration, void *properties, uint32_t *flags) {
	static auto base = reinterpret_cast<void *(*)(void *)>(dlsym(RTLD_DEFAULT, "VTVideoEncoderGetCMBaseObject"));
	static auto storage = reinterpret_cast<uint8_t *(*)(void *)>(dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage"));
	if (auto *session = base && storage ? storage(base(encoder)) : nullptr) {
		if (!at<uint32_t>(session, pluginRequestedCtb)) at<uint32_t>(session, pluginRequestedCtb) = 64;
	}
	return pluginEncode(encoder, token, image, pts, duration, properties, flags);
}
bool hookPlugin() {
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);
		if (!name || !strstr(name, "/AppleGVAHEVCEncoder.bundle/")) continue;
		const auto plugin = reinterpret_cast<uintptr_t>(_dyld_get_image_header(i));
		return at<uintptr_t>(reinterpret_cast<uint8_t *>(plugin), pluginEncodeFrameSlot) == plugin + pluginEncodeFrame &&
			replacePointer<EncodeFrame2>(pluginEncodeFrameSlot, encEncodeFrame, pluginEncode, plugin);
	}
	return false;
}
} // namespace

extern "C" __attribute__((visibility("default")))
// VTPixelTransferSession asks AppleGVA's pixel processor first, and its jobs
// need the VEBOX this device lacks (BGRA sides came out blank). Refuse the
// processor's accelerator: VideoToolbox then uses its Metal transfer instead.
bool forPixelProcess() {
	static const auto prepare = reinterpret_cast<uintptr_t>(dlsym(RTLD_DEFAULT, "AVFPixelProcess_PrepareToTransferImages"));
	void *frames[10];
	const int n = prepare ? backtrace(frames, 10) : 0;
	for (int i = 1; i < n; i++)
		if (reinterpret_cast<uintptr_t>(frames[i]) - prepare < 0x400) return true;
	return false;
}

int AVD_CreateAVDAccelerator(void **accelerator, const void *input, void *metadata) {
	if (forPixelProcess()) return 7;
	if (iclMain() && !hevcEncoderClient()) {
		static const bool icl = appleGvaTested() && loadIcl() && hookMfx();
		if (!icl) return 7;
		static const bool bbTrace = [] {
			if (access("/Users/Shared/nyva-bb-trace", F_OK) == 0) {
				vdencTraceAll<0>(0x790b28, std::make_integer_sequence<int, 24>{});
				vdencTraceAll<1>(0x793548, std::make_integer_sequence<int, 24>{});
			}
			return true;
		}();
		(void)bbTrace;
		static const bool factory = at<uintptr_t>(reinterpret_cast<uint8_t *>(iclBase), iclFactorySlot) == iclBase + iclFactory &&
			replacePointer<Factory>(iclFactorySlot, encFactory, iclFactoryOriginal, iclBase);
		if (!factory) return 7;
		static const bool hevc = replacePointer<HcpCommand>(iclHcpVtable + 22 * 8, hcpDecodePicGen12, iclDecodePic, iclBase) &&
			replacePointer<HcpCommand>(iclHcpVtable + 27 * 8, hcpDecodeSliceGen12, iclDecodeSlice, iclBase);
		if (!hevc) return 7;
		const int result = iclCreate(accelerator, input, metadata);
		if (result || !*accelerator) return result;
		auto *entry = reinterpret_cast<Decode *>(static_cast<uint8_t *>(*accelerator) + 0x58);
		if (*entry != iclDecode) {
			if (!iclDecodeOriginal) iclDecodeOriginal = *entry;
			*entry = iclDecode;
		}
		static int logs;
		if (logs++ < 2) syslog(LOG_NOTICE, "nyva: session on the ICL VA driver");
		return 0;
	}
	if (hevcEncoderClient()) {
		static const bool icl = appleGvaTested() && loadIcl() &&
			at<void *>(reinterpret_cast<uint8_t *>(iclBase), iclSubmitSlot) == dlsym(RTLD_DEFAULT, "IOAccelVideoContextSubmitDataBuffers") &&
			at<void *>(reinterpret_cast<uint8_t *>(iclBase), iclSetUsedSlot) == dlsym(RTLD_DEFAULT, "IOAccelVideoContextSetDataBufferClassUsedBytes") &&
			replacePointer<SetUsedBytes>(iclSetUsedSlot, encSetUsed, iclSetUsed, iclBase) &&
			replacePointer<SubmitBuffers>(iclSubmitSlot, encSubmit, iclSubmitBuffers, iclBase) &&
			at<uintptr_t>(reinterpret_cast<uint8_t *>(iclBase), iclFactorySlot) == iclBase + iclFactory &&
			(standIn = static_cast<uint8_t *>(calloc(1, standInSize))) && (statistics = static_cast<uint8_t *>(calloc(1, statisticsSize))) &&
			replacePointer<DynamicCast>(iclDynamicCastSlot, encDynamicCast, iclDynamicCast, iclBase) &&
			replacePointer<Factory>(iclFactorySlot, encFactory, iclFactoryOriginal, iclBase) &&
			at<uintptr_t>(reinterpret_cast<uint8_t *>(iclBase), iclVdencSlot73) == iclBase + iclVdencExecute &&
			replacePointer<Execute>(iclVdencSlot73, encVdencExecute, iclVdencExecuteOriginal, iclBase) && hookPlugin();
		if (!icl) return 7;
		// B frames (random access) as the session allows them; without the hook
		// the driver rejects them and the encode fails.
		static const bool bframes = at<uintptr_t>(reinterpret_cast<uint8_t *>(iclBase), iclVdencSlot72) == iclBase + iclValidateRefs &&
			replacePointer<ValidateRefs>(iclVdencSlot72, encValidateRefs, iclValidateRefsOriginal, iclBase);
		if (!bframes) return 7;
		const int result = iclCreate(accelerator, input, metadata);
		syslog(LOG_NOTICE, "nyva: HEVC encoder on the ICL VA driver (%d)", result);
		return result;
	}
	if (!load()) return 7;
	int result = driverCreate(accelerator, input, metadata);
	if (result || !*accelerator) return result;
	auto *table = static_cast<uint8_t *>(*accelerator);
	auto *context = *reinterpret_cast<uint8_t **>(table);
	auto *original = *reinterpret_cast<Description **>(context + 0x30);
	// VP9: an ICL twin and its VP9 decode entry.
	void *twin = nullptr;
	const uint8_t *vp9Entry = nullptr;
	static const bool icl = loadIcl();
	uint8_t iclMetadata[0x40] {};
	if (icl && !iclCreate(&twin, input, iclMetadata) && twin) {
		auto *d = *reinterpret_cast<Description **>(iclMetadata + 8);
		for (uint32_t i = 0; d && i < d->count && !vp9Entry; i++)
			for (auto *e = d->slot[i]; e && !vp9Entry; e = *reinterpret_cast<uint8_t **>(e + 0x430))
				if (at<uint32_t>(e, 0) == 1 && at<uint64_t>(e, 8) == 0x1000) vp9Entry = e;
		if (!vp9Entry) {
			iclDestroy(twin);
			twin = nullptr;
		}
	}
	auto *description = convert(original, vp9Entry);
	if (!description) {
		syslog(LOG_ERR, "nyva: unexpected accelerator description");
		driverDestroy(*accelerator);
		*accelerator = nullptr;
		return 7;
	}
	{
		std::lock_guard<std::mutex> guard(lock);
		descriptions[*accelerator] = description;
	}
	auto *slot = reinterpret_cast<GetParameter *>(table + 0x80);
	if (!driverGetParameter) driverGetParameter = *slot;
	*slot = getParameter;
	auto *set = reinterpret_cast<SetParameters *>(table + 0x68);
	if (!driverSetParameters) driverSetParameters = *set;
	*set = setParameters;
	// The H.264 frame decode entry (driver build d265f203...).
	for (int i = 0; i < 16; i++) {
		auto *entry = reinterpret_cast<Decode *>(table + 8 + i * 8);
		if (driverBase && reinterpret_cast<uintptr_t>(*entry) == driverBase + 0x159a4) {
			driverDecode = *entry;
			*entry = decode;
		}
	}
	if (twin) {
		static std::once_flag once;
		std::call_once(once, [&] {
			memcpy(tglFn, table + 8, sizeof(tglFn));
			memcpy(iclFn, static_cast<uint8_t *>(twin) + 8, sizeof(iclFn));
		});
		forwardAll(table, std::make_integer_sequence<int, 16>{});
		*reinterpret_cast<void **>(table + 8) = reinterpret_cast<void *>(createSession);
		*reinterpret_cast<void **>(table + 0x10) = reinterpret_cast<void *>(destroySession);
		*reinterpret_cast<void **>(table + 0x18) = reinterpret_cast<void *>(createAccelerators);
		*reinterpret_cast<void **>(table + 0x30) = reinterpret_cast<void *>(allocatePool);
		*reinterpret_cast<void **>(table + 0x38) = reinterpret_cast<void *>(freePool);
		std::lock_guard<std::mutex> guard(lock);
		twins[*accelerator] = twin;
	}
	*reinterpret_cast<void **>(static_cast<uint8_t *>(metadata) + 8) = description;
	return 0;
}

extern "C" __attribute__((visibility("default")))
int AVD_DestroyAVDAccelerator(void *accelerator) {
	if (iclMain() && !hevcEncoderClient()) return iclDestroy(accelerator);
	if (hevcEncoderClient()) return iclDestroy(accelerator);
	if (!load()) return 5;
	void *description = nullptr, *twin = nullptr;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto it = descriptions.find(accelerator);
		if (it != descriptions.end()) {
			description = it->second;
			descriptions.erase(it);
		}
		auto t = twins.find(accelerator);
		if (t != twins.end()) {
			twin = t->second;
			twins.erase(t);
		}
	}
	const int result = driverDestroy(accelerator);
	if (twin) iclDestroy(twin);
	free(description);
	return result;
}
