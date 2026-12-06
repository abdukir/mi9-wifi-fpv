#!/bin/bash
# fetch-kepyur.sh: get kepyur's analog decoder (github.com/gilankpam/kepyur, GPL-2.0) at the commit fpvrx was
# built and tested against, into rx/third_party/kepyur. fpvrx compiles its native/dsp sources in (see build.sh).
set -e
cd "$(dirname "$0")"
REV=3c9f51de9e75b96e75b0ef01772fdecc4b49eb98
DIR=third_party/kepyur
if [ ! -d "$DIR/.git" ]; then
  mkdir -p "$DIR"; git -C "$DIR" init -q
  git -C "$DIR" remote add origin https://github.com/gilankpam/kepyur.git
fi
git -C "$DIR" fetch -q --depth 1 origin "$REV"
git -C "$DIR" checkout -q FETCH_HEAD
echo "kepyur at $(git -C "$DIR" rev-parse --short HEAD) in rx/$DIR"
