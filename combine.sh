#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 <output_file>"
    exit 1
fi

OUTPUT_FILE="$1"
OUTPUT_NAME=$(basename "$OUTPUT_FILE")
SCRIPT_NAME=$(basename "$0")

find . \( -path ./.git -o -path ./books -o -path ./build -o -path ./third_party -o -path ./logs -o -path ./.claude \) -prune \
    -o -type f ! -name "$OUTPUT_NAME" ! -name "$SCRIPT_NAME" -print \
    | LC_ALL=C sort \
    | while IFS= read -r f; do
        printf '\n=== FILE START: %s ===\n' "${f#./}"
        nl -ba -w1 -s': ' "$f"
    done > "$OUTPUT_FILE"

echo "Saved combined output to $OUTPUT_FILE"
