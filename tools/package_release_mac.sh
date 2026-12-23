#!/usr/bin/env bash
# The macOS release asset: dist/TalesOfTheAbyss-<version>-mac-arm64.zip (Apple Silicon), one folder:
#   Tales of the Abyss.app   the launcher (launcher-ui inside)       toa and toa_jp      USA and Japan
#   libSDL3.0.dylib          SDL3, found by toa through @rpath       libMoltenVK.dylib   Vulkan on Metal (toa loads it first)
#   LICENSE  licenses/  CHANGELOG.md  PLAYING.md  README.txt
#   recomplauncher.json      tells launchers that install from GitHub releases (Quiver) to start the app
# The game keeps toa.ini, memcards and the disc files next to toa, so toa and its libraries stay beside the app, not in it.
# Every Mach-O is arm64, links nothing from Homebrew, and gets an ad-hoc signature (inner files first, then the app);
# a Developer ID signature and notarization are a separate step. No disc data, no models (no AI upscaling on macOS).
#
# Usage (Mac, tree root):
#   bash tools/package_release_mac.sh --version 0.2.0 --docs <dir with CHANGELOG.md PLAYING.md README.txt>
#        --source <source code URL> [--min-macos 14.4] [--build build-mac] [--build-jp build-mac-jp] [--app <Tales of the Abyss.app>] [--moltenvk <libMoltenVK.dylib>] [--out dist] [--test]
# --test: skip the CHANGELOG "## <version>" check (a test package, never a release).
set -euo pipefail
cd "$(dirname "$0")/.."
version= docs= build=build-mac buildjp=build-mac-jp app= mvk= out=dist test=0 source= minos=14.4
while [[ $# -gt 0 ]]; do
    case $1 in
        --version) version=$2; shift 2;; --min-macos) minos=$2; shift 2;; --source) source=$2; shift 2;; --docs) docs=$2; shift 2;; --build) build=$2; shift 2;;
        --build-jp) buildjp=$2; shift 2;;
        --app) app=$2; shift 2;; --moltenvk) mvk=$2; shift 2;; --out) out=$2; shift 2;; --test) test=1; shift;;
        *) echo "unknown argument: $1" >&2; exit 2;;
    esac
done
die() { echo "error: $*" >&2; exit 1; }
[[ $(uname -s) == Darwin ]] || die "macOS only"
[[ $source =~ ^https://[A-Za-z0-9./_-]+$ || ( $test == 1 && -z $source ) ]] || die "--source https://... (the source code page)"
[[ $version =~ ^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$ ]] || die "--version x.y.z"
[[ -n $docs && -f $docs/CHANGELOG.md && -f $docs/PLAYING.md && -f $docs/README.txt ]] ||
    die "--docs <dir> with CHANGELOG.md, PLAYING.md and README.txt"
if [[ $test == 0 ]]; then
    grep -qE "^## ${version//./\\.}([^0-9.]|$)" "$docs/CHANGELOG.md" || die "CHANGELOG.md has no '## $version' section"
fi
toa=$build/bin/toa
jp=$buildjp/bin/toa_jp
sdl=$build/bin/libSDL3.0.dylib
[[ -f $toa ]] || die "no $toa"
[[ -f $jp ]] || die "no $jp (build target toa with -DTOA_REGION=JP)"
if [[ $test == 0 ]]; then
    grep -Fxq "CMAKE_PROJECT_VERSION:STATIC=$version" "$buildjp/CMakeCache.txt" || die "expected toa_jp build version $version"
fi
[[ -f $sdl ]] || sdl=$(find "$build" -name libSDL3.0.dylib -type f -o -name libSDL3.0.dylib -type l | head -1)
[[ -n $sdl && -e $sdl ]] || die "no libSDL3.0.dylib under $build"
if [[ -z $app ]]; then
    # only the .app of the given build: another build dir may hold an older launcher
    apps=$(find "$build" -maxdepth 4 -name "Tales of the Abyss.app" -type d -prune 2>/dev/null)
    [[ -n $apps ]] || die "no Tales of the Abyss.app under $build (build toa_launcher_mac there, or pass --app)"
    [[ $(wc -l <<<"$apps") -eq 1 ]] || die "more than one Tales of the Abyss.app under $build, pass --app:
$apps"
    app=$apps
fi
[[ -n $app && -d $app ]] || die "no Tales of the Abyss.app (--app)"
if [[ -z $mvk ]]; then
    for c in /opt/homebrew/lib/libMoltenVK.dylib /usr/local/lib/libMoltenVK.dylib; do [[ -f $c ]] && { mvk=$c; break; }; done
fi
[[ -n $mvk && -f $mvk ]] || die "no libMoltenVK.dylib (--moltenvk)"
mvk=$(python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$mvk")
mvklic=
for c in "$(dirname "$mvk")/../share/doc/molten-vk/LICENSE" "$(dirname "$mvk")/../LICENSE" "$(dirname "$mvk")/../../LICENSE"; do
    [[ -f $c ]] && { mvklic=$c; break; }
done
[[ -n $mvklic ]] || die "no MoltenVK LICENSE next to $mvk (Apache-2.0 text needed in licenses/)"
plistver=$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" "$app/Contents/Info.plist")
[[ $plistver == "$version" || $test == 1 ]] || die "the app says version $plistver, not $version"

name=TalesOfTheAbyss-$version-mac-arm64
stage=$out/$name
rm -rf "$stage" "$out/$name.zip"
mkdir -p "$stage/licenses"
ditto --norsrc --noextattr "$app" "$stage/Tales of the Abyss.app"
cp "$toa" "$stage/toa"
cp "$jp" "$stage/toa_jp"
games=("$stage/toa" "$stage/toa_jp")
cp -L "$sdl" "$stage/libSDL3.0.dylib"
cp -L "$mvk" "$stage/libMoltenVK.dylib"
chmod 755 "${games[@]}"; chmod 644 "$stage/libSDL3.0.dylib" "$stage/libMoltenVK.dylib"
# Homebrew's MoltenVK names itself by its keg path: the package's copy is @rpath/libMoltenVK.dylib (signed below)
install_name_tool -id @rpath/libMoltenVK.dylib "$stage/libMoltenVK.dylib" 2>/dev/null
# Keep only the path to the shared SDL3 beside each game.
game_rpaths() {
    otool -l "$1" | awk '/cmd LC_RPATH/ {getline; getline; sub(/^ *path /, ""); sub(/ \(offset [0-9]+\)$/, ""); print}'
}
for game in "${games[@]}"; do
    rpaths=$(game_rpaths "$game")
    while IFS= read -r r; do
        [[ -z $r || $r == "@executable_path" ]] || install_name_tool -delete_rpath "$r" "$game" 2>/dev/null
    done <<< "$rpaths"
    rpaths=$(game_rpaths "$game")
    [[ $rpaths == "@executable_path" ]] || die "$game rpaths '$rpaths', want only @executable_path"
done
# licenses: the repo's, without the Windows-only WebView2 SDK and the AI model (not shipped on macOS)
for l in licenses/*; do
    case $(basename "$l") in WebView2-*|Real-ESRGAN-*) continue;; esac
    cp "$l" "$stage/licenses/"
done
cp LICENSE "$stage/LICENSE"
cp recomplauncher.json "$stage/recomplauncher.json"
cp "$mvklic" "$stage/licenses/MoltenVK-APACHE-2.0.txt"
cp "$docs/CHANGELOG.md" "$docs/PLAYING.md" "$stage/"
cp "$docs/CHANGELOG.md" "$stage/Tales of the Abyss.app/Contents/Resources/launcher-ui/CHANGELOG.md"
sed -e "s/{VERSION}/$version/g" -e "s|{SOURCE}|$source|g" "$docs/README.txt" > "$stage/README.txt"

# checks: arm64 only, nothing from Homebrew or a build folder at load time
machos=("${games[@]}" "$stage/libSDL3.0.dylib" "$stage/libMoltenVK.dylib" "$stage/Tales of the Abyss.app/Contents/MacOS/Tales of the Abyss")
for m in "${machos[@]}"; do
    archs=$(lipo -archs "$m"); [[ $archs == arm64 ]] || die "$(basename "$m"): archs '$archs', want arm64 only"
    bad=$(otool -L "$m" | awk 'NR > 1 {print $1}' | grep -vE '^(/usr/lib/|/System/Library/|@rpath/libSDL3\.0\.dylib$|@rpath/libMoltenVK\.dylib$|@executable_path/)' || true)
    [[ -z $bad ]] || die "$(basename "$m") links outside the package: $bad"
    # the oldest macOS it starts on (LC_BUILD_VERSION minos) must not be newer than --min-macos
    v=$(otool -l "$m" | awk '/cmd LC_BUILD_VERSION/ {f = 1} f && $1 == "minos" {print $2; exit}')
    echo "minos $v  $(basename "$m")"
    [[ -n $v ]] && python3 -c 'import sys; a, b = (tuple(map(int, x.split("."))) for x in sys.argv[1:]); sys.exit(a > b)' "$v" "$minos" ||
        die "$(basename "$m") needs macOS ${v:-?}, newer than --min-macos $minos (CMAKE_OSX_DEPLOYMENT_TARGET, the top CMakeLists.txt)"
done
# no build or home paths in the package: drop the debug map (N_OSO object paths) and local symbols, then scan every file
for m in "${machos[@]}"; do strip -S -x "$m" || die "strip failed: $m"; done
leaks=$(find "$stage" -type f -print0 | xargs -0 -n 1 sh -c 'strings -a "$2" | grep -F -e /Users/ -e /home/ -e "$1" | sed "s|^|${2##*/}: |"' sh "$(id -un)" | sort -u || true)
[[ -z $leaks ]] || die "paths in the package (build folder, home folder or user name):
$leaks"
echo "path check: no /Users/, /home/ or user name in any file"
# ad-hoc signature, inside out (no --deep); no extended attributes in the package
xattr -cr "$stage"
codesign --force --sign - --timestamp=none "$stage/libSDL3.0.dylib" "$stage/libMoltenVK.dylib" "${games[@]}"
codesign --force --sign - --timestamp=none "$stage/Tales of the Abyss.app"
for m in "${games[@]}" "$stage/libSDL3.0.dylib" "$stage/libMoltenVK.dylib" "$stage/Tales of the Abyss.app"; do
    codesign --verify --strict "$m" || die "signature check failed: $m"
done
(cd "$out" && ditto -c -k --norsrc --noextattr --keepParent "$name" "$name.zip")
rm -rf "$stage"
zip=$out/$name.zip
echo "zip: $zip"
echo "size: $(stat -f %z "$zip") bytes"
echo "sha256: $(shasum -a 256 "$zip" | awk '{print $1}')"
echo "files:"; zipinfo -1 "$zip" | grep -v '/$' | sed 's/^/  /'
