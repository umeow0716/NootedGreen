//! Copyright © 2026 umeow0716. Licensed under the Thou Shalt Not Profit License version 1.0.
//! See LICENSE for details.

#include "kern_layout.hpp"
#include <Headers/kern_util.hpp>

NYKext nyKext = NYKext::TGL;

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
#define NY_LAYOUT_ENTRIES
#define NY_LAYOUT_ENTRY(c, t, i, v) {NYLayoutClass::c, (t), (i), (v)},
#include "kern_layout_table.inc"
#undef NY_LAYOUT_ENTRY
#undef NY_LAYOUT_ENTRIES
	};

	const char *const kClassNames[] = {
#define NY_LAYOUT_CLASSES
#define NY_LAYOUT_CLASS(name) #name,
#include "kern_layout_table.inc"
#undef NY_LAYOUT_CLASS
#undef NY_LAYOUT_CLASSES
	};
}

size_t nyIclOffset(uint16_t cls, size_t tglOffset) {
	for (const auto &e : kEntries) {
		if (e.cls == cls && e.tgl == tglOffset) {
			PANIC_COND(e.icl == kUnresolved || e.icl == kTglOnly, "nyellow",
			           "layout: %s+0x%zx has no ICL offset", kClassNames[cls], tglOffset);
			return e.icl;
		}
	}
	PANIC("nyellow", "layout: %s+0x%zx missing from the table", kClassNames[cls], tglOffset);
}

bool nyLayoutComplete(bool log) {
	size_t unresolved = 0, unverified = 0;
	for (const auto &e : kEntries) {
		if (e.icl == kUnresolved) {
			unresolved++;
			if (log)
				SYSLOG("nyellow", "layout: %s+0x%x unresolved", kClassNames[e.cls], e.tgl);
		} else if (!e.verified) {
			unverified++;
			if (log)
				SYSLOG("nyellow", "layout: %s+0x%x -> 0x%x unverified", kClassNames[e.cls], e.tgl, e.icl);
		}
	}
	if (log)
		SYSLOG("nyellow", "layout: %zu entries, %zu unresolved, %zu unverified",
		       sizeof(kEntries) / sizeof(kEntries[0]), unresolved, unverified);
	return unresolved == 0 && unverified == 0;
}
