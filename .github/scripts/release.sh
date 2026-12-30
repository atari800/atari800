#!/bin/bash
#
# Collect the packages built by the CI and attach them to the GitHub release
# of the tag. The release is created as a draft, to be completed with
# the source package and published by hand.
#
# usage: release.sh <directory with the artifacts> <version> [tag]
#
# Without a tag the packages are only checked. Needs GH_TOKEN and GH_REPO.

set -e

dir=${1:?missing directory}
version=${2:?missing version}
tag=$3

files=()
add() {
	local found
	found=$(find "$dir" -type f -name "$1")
	if [ -n "$found" ] && [ "$(echo "$found" | wc -l)" -eq 1 ]; then
		files+=("$found")
	elif [ "$2" = optional ] && [ -z "$found" ]; then
		echo "::warning::$1 is missing, rerun the failed jobs to add it"
	else
		echo "::error::expected one $1, found: ${found:-none}"
		exit 1
	fi
}

add "Atari800-$version-x86_64.AppImage"
add "Atari800-$version-i386.AppImage"
add "atari800-$version-falcon_and_firebee.zip"
add "atari800-$version-win64.exe"
add "atari800-$version-win64.zip"
# GitHub is sometimes out of macOS runners, don't fail without this one
add "Atari800-$version-macos-universal.dmg" optional
ls -l "${files[@]}"

# the topmost section of NEWS
notes=$(awk '/^Version /{n++} n==1' DOC/NEWS)
case "$notes" in
	"Version $version "*) ;;
	*)
		echo "::warning::DOC/NEWS does not start with version $version"
		notes="Atari800 $version"
		;;
esac

if [ -z "$tag" ]; then
	echo "Not a release tag, nothing is published. The release notes would be:"
	echo "$notes"
elif gh release view "$tag" > /dev/null 2>&1; then
	echo "Release $tag exists, updating its files"
	gh release upload "$tag" "${files[@]}" --clobber
else
	gh release create "$tag" "${files[@]}" --draft --verify-tag \
		--title "Atari800 v$version" --notes "$notes"
fi
