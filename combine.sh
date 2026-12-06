#!/usr/bin/env bash

if [ -z "$1" ]; then
    echo "Usage: $0 <output_file>"
    exit 1
fi

OUTPUT_FILE="$1"
OUTPUT_NAME=$(basename "$OUTPUT_FILE")
SCRIPT_NAME=$(basename "$0")

find . \( -path ./.git -o -path ./books -o -path ./build -o -path ./third_party -o -path ./logs \) -prune \
    -o -type f ! -name "$OUTPUT_NAME" ! -name "$SCRIPT_NAME" \
    -exec sh -c 'for f; do printf "\n=== FILE START: %s ===\n" "${f#./}"; cat "$f"; done' _ {} + > "$OUTPUT_FILE"

echo "Saved combined output to $OUTPUT_FILE"

