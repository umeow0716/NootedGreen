// ngxlate in.gen11.krn out.gen12.krn [out.gen12.asm] : translate one kernel.
#include "ng_g11to12.hpp"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: ngxlate in.krn out.krn [out.asm]\n");
		return 2;
	}
	std::ifstream f(argv[1], std::ios::binary);
	std::vector<uint8_t> in((std::istreambuf_iterator<char>(f)), {});
	std::vector<uint8_t> out;
	std::string err, text;
	if (!ngTranslateGen11(in.data(), in.size(), out, err, &text, getenv("NGX_DROPDBG0") != nullptr)) {
		fprintf(stderr, "%s: %s\n", argv[1], err.c_str());
		if (argc > 3)
			std::ofstream(argv[3]) << text;
		return 1;
	}
	std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char *>(out.data()), out.size());
	if (argc > 3)
		std::ofstream(argv[3]) << text;
	printf("%zu -> %zu bytes\n", in.size(), out.size());
	return 0;
}
