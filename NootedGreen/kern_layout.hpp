//! Copyright © 2026 umeow0716. Licensed under the Thou Shalt Not Profit License version 1.0.
//! See LICENSE for details.

// Field offsets into Apple's Intel accelerator objects, written as the TGL kext
// offset. NG_OFF returns it unchanged while the TGL kext is the target and maps it
// to the ICL kext layout otherwise (kern_layout_table.inc, generated).

#pragma once
#include <stddef.h>
#include <stdint.h>

enum class NGKext : uint8_t {
	TGL,
	ICL,
};

extern NGKext ngKext;

// -ngicl selects the complete ICL stack: every stage flag of the bring-up
// (-ngicluser, -ngiclgo, -ngicldry, -ngiclpatch, -ngiclfront, -ngiclglfront,
// -ngiclfuture) is implied; alone they keep their old meaning.
bool ngIclArg(const char *name);

namespace NGLayoutClass {
	enum : uint16_t {
#define NG_LAYOUT_CLASSES
#define NG_LAYOUT_CLASS(name) name,
#include "kern_layout_table.inc"
#undef NG_LAYOUT_CLASS
#undef NG_LAYOUT_CLASSES
		Count
	};
}

// ICL offset for a TGL offset of the given class; panics on a missing entry.
size_t ngIclOffset(uint16_t cls, size_t tglOffset);
// True when every table entry has a verified ICL offset (required before the ICL
// kext may be driven).
bool ngLayoutComplete(bool log);

#define NG_OFF(cls, off) \
	(ngKext == NGKext::TGL ? static_cast<size_t>(off) : ngIclOffset(NGLayoutClass::cls, (off)))
