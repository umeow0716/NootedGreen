//! Copyright © 2026 umeow0716. Licensed under the Thou Shalt Not Profit License version 1.0.
//! See LICENSE for details.

// Field offsets into Apple's Intel accelerator objects, written as the TGL kext
// offset. NY_OFF returns it unchanged while the TGL kext is the target and maps it
// to the ICL kext layout otherwise (kern_layout_table.inc, generated).

#pragma once
#include <stddef.h>
#include <stdint.h>

enum class NYKext : uint8_t {
	TGL,
	ICL,
};

extern NYKext nyKext;

namespace NYLayoutClass {
	enum : uint16_t {
#define NY_LAYOUT_CLASSES
#define NY_LAYOUT_CLASS(name) name,
#include "kern_layout_table.inc"
#undef NY_LAYOUT_CLASS
#undef NY_LAYOUT_CLASSES
		Count
	};
}

// ICL offset for a TGL offset of the given class; panics on a missing entry.
size_t nyIclOffset(uint16_t cls, size_t tglOffset);
// True when every table entry has a verified ICL offset (required before the ICL
// kext may be driven).
bool nyLayoutComplete(bool log);

#define NY_OFF(cls, off) \
	(nyKext == NYKext::TGL ? static_cast<size_t>(off) : nyIclOffset(NYLayoutClass::cls, (off)))
