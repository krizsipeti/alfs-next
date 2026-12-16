#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 <output_file>" >&2
    exit 1
fi

OUTPUT_FILE="$1"
OUTPUT_NAME=$(basename "$OUTPUT_FILE")
SCRIPT_NAME=$(basename "$0")

# Szöveges fájl eldöntése MIME-típus alapján
is_text() {
    local mime
    mime=$(file -b --mime-type "$1" 2>/dev/null || echo 'application/octet-stream')
    case "$mime" in
        text/*)                                                         return 0 ;;
        application/json|application/xml|application/javascript|\
        application/x-javascript|application/x-yaml|application/yaml|\
        application/toml|application/x-toml|application/x-sh)           return 0 ;;
        inode/x-empty)                                                  return 0 ;;
        *)                                                              return 1 ;;
    esac
}

# 1. Fejléc (összegzés) — a kimeneti fájl elejére
{
    printf '# alfs-next — combined source snapshot\n'
    printf '# Generated: %s\n' "$(date -Iseconds)"
    printf '# Host: %s\n' "$(uname -srm)"
    if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        printf '# Git branch: %s\n' "$(git rev-parse --abbrev-ref HEAD 2>/dev/null || echo 'n/a')"
        printf '# Git commit: %s\n' "$(git rev-parse --short HEAD 2>/dev/null || echo 'n/a')"
        if [ -n "$(git status --porcelain 2>/dev/null)" ]; then
            printf '# Git status: dirty (uncommitted changes)\n'
        else
            printf '# Git status: clean\n'
        fi
    else
        printf '# Git: not a repository\n'
    fi
    printf '#\n'
} > "$OUTPUT_FILE"

# 2. Fájlok gyűjtése és összefűzése
TOTAL_FILES=0
TOTAL_BYTES=0

find . \
    \( -type d ! -path . \( -name '.*' ! -name '.github' \
                          -o -name books -o -name build \
                          -o -name third_party -o -name logs \) \) -prune \
    -o -type f ! -name "$OUTPUT_NAME" ! -name "$SCRIPT_NAME" -print0 \
    | LC_ALL=C sort -z \
    | while IFS= read -r -d '' f; do
        if ! is_text "$f"; then
            printf '=== SKIPPED (binary): %s ===\n' "${f#./}" >&2
            continue
        fi
        printf '\n=== FILE START: %s ===\n' "${f#./}"
        nl -ba -w1 -s': ' "$f"
        printf '\n=== FILE END: %s ===\n' "${f#./}"
    done >> "$OUTPUT_FILE"

# 3. Lábléc (statisztika) — a kimeneti fájl végére
FILE_COUNT=$(grep -c '^=== FILE START: ' "$OUTPUT_FILE" || true)
BYTE_COUNT=$(wc -c < "$OUTPUT_FILE")
LINE_COUNT=$(wc -l < "$OUTPUT_FILE")

{
    printf '\n# ============================================================\n'
    printf '# SUMMARY\n'
    printf '# Files included: %s\n' "$FILE_COUNT"
    printf '# Total lines:    %s\n' "$LINE_COUNT"
    printf '# Total bytes:    %s\n' "$BYTE_COUNT"
    printf '# ============================================================\n'
} >> "$OUTPUT_FILE"

echo "Saved combined output to $OUTPUT_FILE"
echo "  Files: $FILE_COUNT"
echo "  Lines: $LINE_COUNT"
echo "  Bytes: $BYTE_COUNT"