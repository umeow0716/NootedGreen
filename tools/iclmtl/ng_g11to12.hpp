#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Translate one Gen11 kernel (raw ISA, ending at its last EOT; trailing padding
// is ignored) into Gen12LP ISA. Returns false with a reason in err.
// dropDbg0 removes the compiler's "mov dbg0.0 0" (needed to fit some
// in-place translations).
bool ngTranslateGen11(const void *in, size_t inLen, std::vector<uint8_t> &out, std::string &err,
                      std::string *gen12Text = nullptr, bool dropDbg0 = false);
// Text-level rewrite only (IGA Gen11 syntax in, Gen12 syntax out).
std::string ngTranslateText(const std::string &gen11, bool dropDbg0 = false);
// The kernel driver runs a Gen12 kernel only if it starts with this compacted
// instruction: (W) mov (8|M0) r127.0<1>:f r127.0<8;8,1>:f (a no-op).
constexpr uint8_t kNgMarker[8] = {0x61, 0x00, 0x7f, 0x64, 0x00, 0x7f, 0x10, 0x00};
