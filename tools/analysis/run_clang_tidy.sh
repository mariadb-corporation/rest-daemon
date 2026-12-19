#!/usr/bin/env bash
# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

# Runs clang-tidy (checks in .clang-tidy) on the daemon's own code and fails
# on any warning (docs/fuzzing-plan.md, phase 5.1).
#
#   tools/analysis/run_clang_tidy.sh <build> [file-regex]
#
# <build> must hold compile_commands.json (CMAKE_EXPORT_COMPILE_COMMANDS=ON).
# file-regex limits the run, e.g. 'filter_object_generator'. The report is
# written to <build>/clang-tidy.txt.
#
# Environment: CLANG_TIDY_DIR, the folder with clang-tidy and run-clang-tidy
# (default: PATH, then Homebrew's LLVM); CLANG_TIDY_JOBS (default: all cores).
set -euo pipefail

if [[ $# -lt 1 || ! -f "$1/compile_commands.json" ]]; then
  echo "usage: $0 <build with compile_commands.json> [file-regex]" >&2
  exit 2
fi
build=$(cd "$1" && pwd)
filter=${2:-}
source_dir=$(cd "$(dirname "$0")/../.." && pwd)

tool_dir=${CLANG_TIDY_DIR:-}
if [[ -z "$tool_dir" ]]; then
  if command -v run-clang-tidy >/dev/null; then
    tool_dir=$(dirname "$(command -v run-clang-tidy)")
  elif [[ -x /opt/homebrew/opt/llvm/bin/run-clang-tidy ]]; then
    tool_dir=/opt/homebrew/opt/llvm/bin
  else
    echo "run-clang-tidy not found: set CLANG_TIDY_DIR" >&2
    exit 2
  fi
fi

if command -v nproc >/dev/null; then
  cores=$(nproc)
else
  cores=$(sysctl -n hw.ncpu)
fi
jobs=${CLANG_TIDY_JOBS:-$cores}

extra_args=()
if [[ "$(uname)" == Darwin ]]; then
  # Homebrew's clang reads the SDK from its config file; clang-tidy does not.
  extra_args+=("-extra-arg=-isysroot$(xcrun --show-sdk-path)")
fi

files="$source_dir/src/(mysql_rest_service|http)/src/.*${filter}.*\.(cc|c)$"
report="$build/clang-tidy.txt"

echo "clang-tidy: $("$tool_dir/clang-tidy" --version | grep -i version | head -1)"
# run-clang-tidy exits non-zero on a warning only with WarningsAsErrors;
# judge by the report instead.
"$tool_dir/run-clang-tidy" -p "$build" -quiet -j "$jobs" \
  -clang-tidy-binary "$tool_dir/clang-tidy" \
  ${extra_args[@]+"${extra_args[@]}"} "$files" >"$report" 2>&1 || true

if ! grep -qE 'Running clang-tidy .* for [1-9][0-9]* files' "$report"; then
  echo "clang-tidy ran on no file (filter: '$filter')" >&2
  exit 2
fi

# A header's warning is reported once per file that includes it. The static
# analyzer reports into a header outside the header filter when the path
# started in our code; drop those in extra/ (RapidJSON's dtoa and Stack, read
# 2026-12-19: false positives).
# A header reached by two paths (include/x.h, src/../include/x.h) is one.
warnings=$(grep -E ': (warning|error):' "$report" |
  perl -pe '1 while s{/[^/:]+/\.\./}{/}' | grep -v "^$source_dir/extra/" |
  sort -u || true)
if [[ -z "$warnings" ]]; then
  echo "clang-tidy: no warnings"
  exit 0
fi

echo "$warnings" | sed "s|$source_dir/||"
echo
echo "clang-tidy: $(echo "$warnings" | wc -l | tr -d ' ') warnings (report: $report)"
echo "$warnings" | grep -oE '\[[a-zA-Z0-9.,-]+\]$' | sort | uniq -c | sort -rn
exit 1
