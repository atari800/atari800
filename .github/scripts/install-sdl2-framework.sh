#!/bin/bash
#
# Install the official (universal arm64 + x86_64) SDL2 framework to
# /Library/Frameworks and, as the framework comes without sdl2-config,
# create one in <prefix>/bin for our configure script.
#
# Homebrew is not used for SDL2 because it has no binary packages for Intel
# Macs anymore: building sdl2-compat, sdl3 and mainly cmake took 35 minutes.
#
# Usage: install-sdl2-framework.sh <prefix>

set -e

SDL2_VERSION=2.32.10
SDL2_SHA256=4a7ac31640d70214e848f994be8a12849c0f97918a7e6c2e27a40036166d1a7f
FWDIR=/Library/Frameworks
PREFIX=${1:?missing prefix}

tmp=$(mktemp -d)
curl -sSfL --retry 3 -o "$tmp/SDL2.dmg" \
	"https://github.com/libsdl-org/SDL/releases/download/release-$SDL2_VERSION/SDL2-$SDL2_VERSION.dmg"
echo "$SDL2_SHA256  $tmp/SDL2.dmg" | shasum -a 256 -c -
mkdir "$tmp/mnt"
hdiutil attach -quiet -nobrowse -readonly -mountpoint "$tmp/mnt" "$tmp/SDL2.dmg"
sudo rm -rf "$FWDIR/SDL2.framework"
sudo cp -R "$tmp/mnt/SDL2.framework" "$FWDIR/"
hdiutil detach -quiet "$tmp/mnt"
rm -rf "$tmp"

# The first rpath is for Atari800.app, the second one for running the test
# programs of configure (and the bare binary) on the build machine.
mkdir -p "$PREFIX/bin"
cat > "$PREFIX/bin/sdl2-config" <<EOF
#!/bin/sh
for arg; do
	case "\$arg" in
		--version) echo $SDL2_VERSION ;;
		--cflags) echo "-I$FWDIR/SDL2.framework/Headers -F$FWDIR" ;;
		--libs) echo "-F$FWDIR -framework SDL2 -Wl,-rpath,@executable_path/../Frameworks -Wl,-rpath,$FWDIR" ;;
	esac
done
EOF
chmod +x "$PREFIX/bin/sdl2-config"
