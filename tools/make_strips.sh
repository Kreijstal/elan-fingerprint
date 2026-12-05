#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
# usage: make_strips.sh <dataset-dir> <algo>   (re-stitches every session into <session>/strips)
set -e
D=$(realpath "$1"); ALGO=${2:-new-inv-sm1}
R=$(dirname "$(realpath "$0")")/../build/tests/elan-replay
for S in "$D"/elan-session-*; do
  N=$(ls "$S/frames" | sed 's/-.*//' | sort -u | sed 's/^s0*//' | paste -sd,)
  [ -z "$N" ] && continue
  rm -rf "$S/strips"
  "$R" "$S/frames" "$S/strips" "$ALGO" "$N" - >/dev/null 2>&1
done
