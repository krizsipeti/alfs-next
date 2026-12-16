#!/usr/bin/env bash
set -euo pipefail

# --- Konfiguráció (környezeti változóból felülírható) ---
GITHUB_OWNER="${GITHUB_OWNER:-krizsipeti}"
GITHUB_REPO="${GITHUB_REPO:-alfs-next}"
GITHUB_BRANCH="${GITHUB_BRANCH:-main}"
RAW_BASE="https://raw.githubusercontent.com/${GITHUB_OWNER}/${GITHUB_REPO}/refs/heads/${GITHUB_BRANCH}"

is_text() {
    local mime
    mime=$(file -b --mime-type "$1" 2>/dev/null || echo 'application/octet-stream')
    case "$mime" in
        text/*) return 0 ;;
        application/json|application/xml|application/javascript|\
        application/x-javascript|application/x-yaml|application/yaml|\
        application/toml|application/x-toml|application/x-sh) return 0 ;;
        inode/x-empty) return 0 ;;
        *) return 1 ;;
    esac
}

category_of() {
    case "$1" in
        .github/*|README.md)                                  echo "docs" ;;
        src/core/*|include/alfs/core/*)                       echo "core" ;;
        src/parser/*|include/alfs/parser/*)                   echo "parser" ;;
        src/runner/*|include/alfs/runner/*)                   echo "runner" ;;
        src/tui/*|include/alfs/tui/*)                         echo "tui" ;;
        src/cli/*|src/main.cpp)                               echo "cli" ;;
        rules/*|cmake/*|CMakeLists.txt|distro.example.toml)   echo "build" ;;

        tests/test_config.cpp|tests/test_plan_inputs.cpp|\
        tests/test_value_setting.cpp|tests/test_accounts.cpp|\
        tests/test_kernel_version.cpp)                        echo "tests-core" ;;
        tests/test_book_refs.cpp|tests/test_book_order.cpp|\
        tests/test_command_markup.cpp|tests/test_resolver.cpp|\
        tests/test_blfs_overlay.cpp|tests/test_optional_flags.cpp) echo "tests-parser" ;;
        tests/test_command_spec.cpp|tests/test_package_commands.cpp|\
        tests/test_output_commands.cpp)                       echo "tests-cli" ;;
        tests/test_tui_state.cpp|tests/test_report_views.cpp|\
        tests/test_log_viewer.cpp|tests/test_workflow.cpp|\
        tests/test_saved_defaults.cpp|tests/test_run_history.cpp|\
        tests/test_menu_layout.cpp)                           echo "tests-tui" ;;
        tests/test_host_resources.cpp|tests/test_build_tree_placement.cpp|\
        tests/test_rootfs_deploy.cpp|tests/test_host_requirements.cpp|\
        tests/test_bootstrap.cpp|tests/test_chroot_environment.hpp|\
        tests/test_sandbox.cpp|tests/test_source_lifecycle.cpp|\
        tests/test_resume.cpp|tests/test_status.cpp|\
        tests/test_progress.cpp|tests/test_report.cpp|\
        tests/test_manifest.cpp|tests/test_package_export.cpp|\
        tests/test_prefetch.cpp|tests/test_image.cpp|\
        tests/test_disk_image.cpp|tests/test_artifact.cpp|\
        tests/test_archive_io.cpp|tests/test_host_tools.cpp|\
        tests/test_installed_db.cpp|tests/test_kernel_firmware.cpp|\
        tests/test_overlay_tracking.cpp|tests/test_chown_shim.cpp|\
        tests/test_package_removal.cpp|tests/test_job_runner.cpp|\
        tests/test_build_monitor.cpp)                         echo "tests-runner" ;;
        tests/*)                                              echo "tests-other" ;;
        *)                                                    echo "root" ;;
    esac
}

run_find() {
    find . \
        \( -type d ! -path . \( -name '.*' ! -name '.github' \
                              -o -name books -o -name build \
                              -o -name third_party -o -name logs \) \) -prune \
        -o -type f ! -name "$OUTPUT_NAME" ! -name "$SCRIPT_NAME" -print0
}

collect_files() {
    FILES=()
    SKIPPED=()
    while IFS= read -r -d '' f; do
        if is_text "$f"; then
            FILES+=("$f")
        else
            SKIPPED+=("$f")
        fi
    done < <(run_find | LC_ALL=C sort -z)
}

raw_url_for() {
    local rel="$1"
    printf '%s/%s' "$RAW_BASE" "$rel"
}

write_header() {
    printf '# alfs-next — combined source snapshot (%s)\n' "${1:-full}"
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
    printf '# Raw base: %s\n' "$RAW_BASE"
    printf '#\n'
    printf '# Files in this snapshot (raw GitHub URLs):\n'
    for f in "${FILES[@]}"; do
        local rel="${f#./}"
        [ "$(category_of "$rel")" = "${1:-full}" ] || [ "${1:-full}" = "full" ] || continue
        printf '#   %-60s %s\n' "$rel" "$(raw_url_for "$rel")"
    done
    printf '#\n'
}

write_summary() {
    local outfile="$1"
    local fc lc bc
    fc=$(grep -c '^=== FILE START:' "$outfile" || true)
    lc=$(wc -l < "$outfile")
    bc=$(wc -c < "$outfile")
    {
        printf '\n# ============================================================\n'
        printf '# SUMMARY\n'
        printf '# Files included: %s\n' "$fc"
        printf '# Total lines:    %s\n' "$lc"
        printf '# Total bytes:    %s\n' "$bc"
        printf '# ============================================================\n'
    } >> "$outfile"
}

emit_category() {
    local category="$1"
    local outfile="$2"
    {
        write_header "$category"
        for f in "${FILES[@]}"; do
            local rel="${f#./}"
            [ "$(category_of "$rel")" = "$category" ] || continue
            printf '\n=== FILE START: %s ===\n' "$rel"
            printf '# RAW URL: %s\n' "$(raw_url_for "$rel")"
            nl -ba -w1 -s': ' "$f"
            printf '\n=== FILE END: %s ===\n' "$rel"
        done
    } > "$outfile"
    write_summary "$outfile"
}

emit_full() {
    local outfile="$1"
    {
        write_header "full"
        for f in "${FILES[@]}"; do
            local rel="${f#./}"
            printf '\n=== FILE START: %s ===\n' "$rel"
            printf '# RAW URL: %s\n' "$(raw_url_for "$rel")"
            nl -ba -w1 -s': ' "$f"
            printf '\n=== FILE END: %s ===\n' "$rel"
        done
    } > "$outfile"
    write_summary "$outfile"
}

ensure_parent_dir() {
    local target="$1"
    local dir
    dir=$(dirname -- "$target")
    [ "$dir" = "." ] || mkdir -p -- "$dir"
}

# ---- main ----
SCRIPT_NAME=$(basename "$0")

# Új mód: csak a linkek listázása
if [ "${1:-}" = "--urls" ]; then
    [ "$#" -eq 1 ] || [ "$#" -eq 2 ] || { echo "Usage: $0 --urls [output_file]" >&2; exit 1; }
    OUTPUT_NAME=""
    collect_files
    OUT="${2:-/dev/stdout}"
    if [ "$OUT" != "/dev/stdout" ]; then ensure_parent_dir "$OUT"; fi
    {
        for f in "${FILES[@]}"; do
            rel="${f#./}"
            printf '%s\n' "$(raw_url_for "$rel")"
        done
    } > "$OUT"
    if [ "$OUT" != "/dev/stdout" ]; then
        echo "Saved URLs to $OUT (${#FILES[@]} files)" >&2
    fi
    exit 0
fi

# Mód: --split
if [ "${1:-}" = "--split" ]; then
    [ "$#" -eq 2 ] || { echo "Usage: $0 --split <prefix>" >&2; exit 1; }
    PREFIX="$2"
    OUTPUT_NAME=""
    ensure_parent_dir "${PREFIX}-core.txt"
    collect_files

    for cat in core parser runner tui cli tests-core tests-parser tests-runner \
               tests-tui tests-cli tests-other tests docs build root; do
        OUT="${PREFIX}-${cat}.txt"
        emit_category "$cat" "$OUT"
        fc=$(grep -c '^=== FILE START:' "$OUT" || true)
        if [ "$fc" -eq 0 ]; then rm -f "$OUT"; continue; fi
        lc=$(wc -l < "$OUT")
        bc=$(wc -c < "$OUT")
        printf '%-30s files=%-4s lines=%-6s bytes=%s\n' "$OUT" "$fc" "$lc" "$bc"
    done

    # Külön URL-lista is a split mellé
    URL_OUT="${PREFIX}-urls.txt"
    {
        for f in "${FILES[@]}"; do
            rel="${f#./}"
            printf '%s\n' "$(raw_url_for "$rel")"
        done
    } > "$URL_OUT"
    echo "URLs: $URL_OUT"

    if [ "${#SKIPPED[@]}" -gt 0 ]; then
        echo "Skipped (binary): ${#SKIPPED[@]} files" >&2
        for f in "${SKIPPED[@]}"; do echo "  ${f#./}" >&2; done
    fi
    exit 0
fi

# Mód: --only
if [ "${1:-}" = "--only" ]; then
    [ "$#" -eq 3 ] || { echo "Usage: $0 --only <category> <output_file>" >&2; exit 1; }
    CATEGORY="$2"
    OUTPUT_FILE="$3"
    OUTPUT_NAME=$(basename "$OUTPUT_FILE")
    ensure_parent_dir "$OUTPUT_FILE"
    collect_files
    emit_category "$CATEGORY" "$OUTPUT_FILE"
    fc=$(grep -c '^=== FILE START:' "$OUTPUT_FILE" || true)
    echo "Saved: $OUTPUT_FILE ($CATEGORY, files=$fc)"
    exit 0
fi

# Egybefüggő mód
[ "$#" -eq 1 ] || { echo "Usage: $0 <output_file>" >&2; echo "       $0 --split <prefix>" >&2; echo "       $0 --only <category> <output_file>" >&2; echo "       $0 --urls [output_file]" >&2; exit 1; }

OUTPUT_FILE="$1"
OUTPUT_NAME=$(basename "$OUTPUT_FILE")
ensure_parent_dir "$OUTPUT_FILE"
collect_files
emit_full "$OUTPUT_FILE"

fc=$(grep -c '^=== FILE START:' "$OUTPUT_FILE" || true)
lc=$(wc -l < "$OUTPUT_FILE")
bc=$(wc -c < "$OUTPUT_FILE")
echo "Saved: $OUTPUT_FILE (files=$fc lines=$lc bytes=$bc)"

if [ "$bc" -gt 500000 ]; then
    echo "WARNING: output is $((bc / 1024)) KB — likely exceeds web AI context limits." >&2
    echo "         Use: $0 --split <prefix>   to get per-module files." >&2
fi