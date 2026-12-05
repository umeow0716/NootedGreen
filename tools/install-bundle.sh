#!/bin/sh
# Install GPU bundles into /Library/GPUBundles (run as root):
#   install-bundle.sh path/to/Name.bundle...
# Keep the executables in their bundles. WindowServer loads the ICL fronts
# from here at boot, and WebKit's in-process decoder loads the VA adapter
# through the AppleIntelICLGraphicsVADriver bundle alias.
set -eu
for src in "$@"; do
	name=$(basename "$src" .bundle)
	dst=/Library/GPUBundles/$name.bundle
	rm -rf "$dst"
	cp -R "$src" "$dst"
done
