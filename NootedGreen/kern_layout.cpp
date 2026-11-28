//! Copyright © 2026 umeow0716. Licensed under the Thou Shalt Not Profit License version 1.0.
//! See LICENSE for details.

#include "kern_layout.hpp"
#include <Headers/kern_util.hpp>

NGKext ngKext = NGKext::TGL;

bool ngIclArg(const char *name) { return ngKext == NGKext::ICL || checkKernelArgument(name); }

namespace {
	struct Entry {
		uint16_t cls;
		uint32_t tgl;
		uint32_t icl;
		bool verified;
	};

	constexpr uint32_t kUnresolved = 0xFFFFFFFFU;
	constexpr uint32_t kTglOnly = 0xFFFFFFFEU;

	constexpr Entry kEntries[] = {
#define NG_LAYOUT_ENTRIES
#define NG_LAYOUT_ENTRY(c, t, i, v) {NGLayoutClass::c, (t), (i), (v)},
#include "kern_layout_table.inc"
#undef NG_LAYOUT_ENTRY
#undef NG_LAYOUT_ENTRIES
	};

	const char *const kClassNames[] = {
#define NG_LAYOUT_CLASSES
#define NG_LAYOUT_CLASS(name) #name,
#include "kern_layout_table.inc"
#undef NG_LAYOUT_CLASS
#undef NG_LAYOUT_CLASSES
	};
}

size_t ngIclOffset(uint16_t cls, size_t tglOffset) {
	for (const auto &e : kEntries) {
		if (e.cls == cls && e.tgl == tglOffset) {
			PANIC_COND(e.icl == kUnresolved || e.icl == kTglOnly, "ngreen",
			           "layout: %s+0x%zx has no ICL offset", kClassNames[cls], tglOffset);
			return e.icl;
		}
	}
	PANIC("ngreen", "layout: %s+0x%zx missing from the table", kClassNames[cls], tglOffset);
}

bool ngLayoutComplete(bool log) {
	size_t unresolved = 0, unverified = 0;
	for (const auto &e : kEntries) {
		if (e.icl == kUnresolved) {
			unresolved++;
			if (log)
				SYSLOG("ngreen", "layout: %s+0x%x unresolved", kClassNames[e.cls], e.tgl);
		} else if (!e.verified) {
			unverified++;
			if (log)
				SYSLOG("ngreen", "layout: %s+0x%x -> 0x%x unverified", kClassNames[e.cls], e.tgl, e.icl);
		}
	}
	if (log)
		SYSLOG("ngreen", "layout: %zu entries, %zu unresolved, %zu unverified",
		       sizeof(kEntries) / sizeof(kEntries[0]), unresolved, unverified);
	return unresolved == 0 && unverified == 0;
}
