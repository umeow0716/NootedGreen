#!/bin/sh
# Install GPU bundles into /Library/GPUBundles (run as root):
#   install-bundle.sh path/to/Name.bundle...
# The code in Contents/MacOS goes to /usr/local/lib/NootedYellow and the
# bundle links to it. Sandboxed system daemons (replayd, which
# records the screen) may read /Library/GPUBundles but not map code from it;
# their profiles allow /usr/local/lib. A bundle whose code they cannot map
# costs them Metal, and AppleGVA then runs Apple's own Ice Lake VA driver
# (screen recordings came out green).
set -eu
lib=/usr/local/lib/NootedYellow
mkdir -p "$lib"
for src in "$@"; do
	name=$(basename "$src" .bundle)
	dst=/Library/GPUBundles/$name.bundle
	rm -rf "$dst"
	cp -R "$src" "$dst"
	for f in "$dst"/Contents/MacOS/*; do
		[ -f "$f" ] && [ ! -L "$f" ] || continue
		exe=$(basename "$f")
		# Replace, not overwrite: running processes keep the old file mapped.
		rm -f "$lib/$exe"
		mv "$f" "$lib/$exe"
		ln -s "$lib/$exe" "$f"
	done
done
