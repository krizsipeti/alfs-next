#!/usr/bin/env bash
set -euo pipefail

# ============================================================
# Konfiguráció (környezeti változóból felülírható)
# ============================================================
GITHUB_OWNER="${GITHUB_OWNER:-krizsipeti}"
GITHUB_REPO="${GITHUB_REPO:-alfs-next}"
GITHUB_BRANCH="${GITHUB_BRANCH:-main}"
URL_FORMAT="${URL_FORMAT:-blob}"
STRIP_COMMENTS="${STRIP_COMMENTS:-0}"

SCRIPT_NAME=$(basename "$0")

# ============================================================
# Segédfüggvények
# ============================================================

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

comment_style_of() {
    local f="$1" base ext
    base=$(basename "$f")
    case "$base" in
        Makefile|makefile|GNUmakefile|Dockerfile|CMakeLists.txt)
            echo "hash"; return ;;
    esac
    ext="${f##*.}"
    case "$ext" in
        c|h|cpp|cc|cxx|hpp|hxx|ipp|inl|tpp|c++|h++|\
        rs|go|js|ts|jsx|tsx|java|kt|swift|scala|cs|d)
            echo "c"; return ;;
        sh|bash|zsh|fish|py|rb|pl|pm|r|cmake|toml|yaml|yml|conf|ini|cfg|service)
            echo "hash"; return ;;
        xml|html|htm|svg|xhtml)
            echo "xml"; return ;;
        *)
            echo "none"; return ;;
    esac
}

# Fájlok listája. Git repóban a követett és a nem ignorált új fájlok, így a
# .gitignore-ban szereplő kimenetek (distro.toml, build-plan*, rootfs, ...)
# kimaradnak. Git nélkül find, a build kimenetek kihagyásával.
run_find() {
    if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        git ls-files -z --cached --others --exclude-standard \
            | while IFS= read -r -d '' f; do
                  case "$f" in
                      .*|*/.*) case "$f" in .github/*) ;; *) continue ;; esac ;;
                  esac
                  case "$f" in
                      books/*|build/*|third_party/*|logs/*) continue ;;
                  esac
                  [ -f "$f" ] && [ ! -L "$f" ] || continue
                  printf './%s\0' "$f"
              done
        return
    fi
    find . \
        \( -type d ! -path . \( -name '.*' ! -name '.github' \
                              -o -name books -o -name build -o -name 'cmake-build-*' \
                              -o -name third_party -o -name logs \
                              -o -name rootfs -o -name packages -o -name 'build-plan' \) \) -prune \
        -o -type f ! -name 'build-plan*.json' ! -name '*.lock' -print0
}

# Soha be nem gyűjtendő fájlok: a distro.toml jelszó-hash-eket tárolhat, a
# kimenet és a szkript önmaga, valamint korábbi snapshotok és URL-listák.
is_excluded() {
    local f="$1" base first
    base=$(basename -- "$f")
    case "$base" in
        distro.toml|"$SCRIPT_NAME") return 0 ;;
    esac
    [ -n "$OUTPUT_NAME" ] && [ "$base" = "$OUTPUT_NAME" ] && return 0
    IFS= read -r first < "$f" 2>/dev/null || first=""
    case "$first" in
        "# alfs-next — combined source snapshot"*) return 0 ;;
    esac
    case "$base" in
        *-urls.txt)
            case "$first" in
                https://github.com/*|https://raw.githubusercontent.com/*) return 0 ;;
            esac ;;
    esac
    return 1
}

collect_files() {
    FILES=()
    SKIPPED=()
    while IFS= read -r -d '' f; do
        is_excluded "$f" && continue
        if is_text "$f"; then
            FILES+=("$f")
        else
            SKIPPED+=("$f")
        fi
    done < <(run_find | LC_ALL=C sort -z)
}

url_for() {
    local rel="$1"
    case "$URL_FORMAT" in
        raw)
            printf 'https://raw.githubusercontent.com/%s/%s/refs/heads/%s/%s' \
                "$GITHUB_OWNER" "$GITHUB_REPO" "$GITHUB_BRANCH" "$rel" ;;
        blob|*)
            printf 'https://github.com/%s/%s/blob/%s/%s' \
                "$GITHUB_OWNER" "$GITHUB_REPO" "$GITHUB_BRANCH" "$rel" ;;
    esac
}

ensure_parent_dir() {
    local target="$1" dir
    dir=$(dirname -- "$target")
    [ "$dir" = "." ] || mkdir -p -- "$dir"
}

# ============================================================
# Fájltörzs kibocsátása (komment + üres sor szűréssel)
# ============================================================
emit_file_body() {
    local f="$1"

    if [ "$STRIP_COMMENTS" != "1" ]; then
        nl -ba -w1 -s': ' "$f"
        return
    fi

    local style
    style=$(comment_style_of "$f")

    case "$style" in
        c)
            awk '
                BEGIN { line=0; block=0; printed=0 }
                {
                    line++
                    if (block) {
                        if (index($0, "*/") > 0) block = 0
                        next
                    }
                    if ($0 ~ /^[ \t]*\/\*/) {
                        if (index($0, "*/") == 0) { block = 1; next }
                        rest = $0
                        sub(/^[ \t]*\/\*.*\*\//, "", rest)
                        if (rest ~ /[^ \t]/) { printed = 1; print line ": " $0 }
                        next
                    }
                    if ($0 ~ /^[ \t]*\/\//) next
                    if ($0 ~ /^[ \t]*$/) next
                    printed = 1
                    print line ": " $0
                }
                END {
                    if (!printed) {
                        if (line == 0) print "[empty file]"
                        else print "[all " line " line(s) are comments or blank - stripped]"
                    }
                }
            ' "$f"
            ;;
        hash)
            awk '
                BEGIN { line=0; printed=0 }
                {
                    line++
                    if ($0 ~ /^#!/) { printed = 1; print line ": " $0; next }
                    if ($0 ~ /^[ \t]*#/) next
                    if ($0 ~ /^[ \t]*$/) next
                    printed = 1
                    print line ": " $0
                }
                END {
                    if (!printed) {
                        if (line == 0) print "[empty file]"
                        else print "[all " line " line(s) are comments or blank - stripped]"
                    }
                }
            ' "$f"
            ;;
        xml)
            awk '
                BEGIN { line=0; block=0; printed=0 }
                {
                    line++
                    if (block) {
                        if (index($0, "-->") > 0) block = 0
                        next
                    }
                    if ($0 ~ /^[ \t]*<!--/) {
                        if (index($0, "-->") == 0) { block = 1; next }
                        rest = $0
                        sub(/^[ \t]*<!--.*-->/, "", rest)
                        if (rest ~ /[^ \t]/) { printed = 1; print line ": " $0 }
                        next
                    }
                    if ($0 ~ /^[ \t]*$/) next
                    printed = 1
                    print line ": " $0
                }
                END {
                    if (!printed) {
                        if (line == 0) print "[empty file]"
                        else print "[all " line " line(s) are comments or blank - stripped]"
                    }
                }
            ' "$f"
            ;;
        *)
            nl -ba -w1 -s': ' "$f"
            ;;
    esac
}

# ============================================================
# Fejléc / lábléc / kibocsátás
# ============================================================

write_header() {
    local scope="${1:-full}"
    printf '# alfs-next — combined source snapshot (%s)\n' "$scope"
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
    printf '# Repo:   https://github.com/%s/%s\n' "$GITHUB_OWNER" "$GITHUB_REPO"
    printf '# Branch: %s\n' "$GITHUB_BRANCH"
    printf '# URLs:   %s (override with URL_FORMAT=raw)\n' "$URL_FORMAT"
    if [ "$STRIP_COMMENTS" = "1" ]; then
        printf '# Strip:  comments+blank (full-line comments and empty lines removed; line numbers = original positions)\n'
    else
        printf '# Strip:  none (comments and blank lines kept)\n'
    fi
    printf '#\n'
    printf '# Files in this snapshot:\n'
    local f rel
    for f in "${FILES[@]}"; do
        rel="${f#./}"
        if [ "$scope" != "full" ] && [ "$(category_of "$rel")" != "$scope" ]; then
            continue
        fi
        printf '#   %-60s %s\n' "$rel" "$(url_for "$rel")"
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
        printf '# Strip:          %s\n' "$([ "$STRIP_COMMENTS" = "1" ] && echo 'comments+blank' || echo 'none')"
        printf '# ============================================================\n'
    } >> "$outfile"
}

emit_category() {
    local category="$1" outfile="$2"
    {
        write_header "$category"
        for f in "${FILES[@]}"; do
            local rel="${f#./}"
            [ "$(category_of "$rel")" = "$category" ] || continue
            printf '\n=== FILE START: %s ===\n' "$rel"
            printf '# URL: %s\n' "$(url_for "$rel")"
            emit_file_body "$f"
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
            printf '# URL: %s\n' "$(url_for "$rel")"
            emit_file_body "$f"
            printf '\n=== FILE END: %s ===\n' "$rel"
        done
    } > "$outfile"
    write_summary "$outfile"
}

# ============================================================
# Módok
# ============================================================

run_urls() {
    local out="${1:-/dev/stdout}"
    OUTPUT_NAME=""
    collect_files
    [ "$out" = "/dev/stdout" ] || ensure_parent_dir "$out"
    {
        for f in "${FILES[@]}"; do
            printf '%s\n' "$(url_for "${f#./}")"
        done
    } > "$out"
    [ "$out" = "/dev/stdout" ] || echo "Saved URLs to $out (${#FILES[@]} files)" >&2
}

run_split() {
    local prefix="$1"
    OUTPUT_NAME=""
    ensure_parent_dir "${prefix}-core.txt"
    collect_files

    local cat out fc lc bc
    for cat in core parser runner tui cli \
               tests-core tests-parser tests-runner tests-tui tests-cli tests-other \
               docs build root; do
        out="${prefix}-${cat}.txt"
        emit_category "$cat" "$out"
        fc=$(grep -c '^=== FILE START:' "$out" || true)
        if [ "$fc" -eq 0 ]; then rm -f "$out"; continue; fi
        lc=$(wc -l < "$out")
        bc=$(wc -c < "$out")
        printf '%-30s files=%-4s lines=%-6s bytes=%s\n' "$out" "$fc" "$lc" "$bc"
    done

    local url_out="${prefix}-urls.txt"
    {
        for f in "${FILES[@]}"; do
            printf '%s\n' "$(url_for "${f#./}")"
        done
    } > "$url_out"
    echo "URLs: $url_out"

    if [ "${#SKIPPED[@]}" -gt 0 ]; then
        echo "Skipped (binary): ${#SKIPPED[@]} files" >&2
        for f in "${SKIPPED[@]}"; do echo "  ${f#./}" >&2; done
    fi
}

run_only() {
    local category="$1" output_file="$2"
    OUTPUT_NAME=$(basename "$output_file")
    ensure_parent_dir "$output_file"
    collect_files
    emit_category "$category" "$output_file"
    local fc
    fc=$(grep -c '^=== FILE START:' "$output_file" || true)
    echo "Saved: $output_file ($category, files=$fc)"
}

run_full() {
    local output_file="$1"
    OUTPUT_NAME=$(basename "$output_file")
    ensure_parent_dir "$output_file"
    collect_files
    emit_full "$output_file"

    local fc lc bc
    fc=$(grep -c '^=== FILE START:' "$output_file" || true)
    lc=$(wc -l < "$output_file")
    bc=$(wc -c < "$output_file")
    echo "Saved: $output_file (files=$fc lines=$lc bytes=$bc)"

    if [ "$bc" -gt 500000 ]; then
        echo "WARNING: output is $((bc / 1024)) KB — likely exceeds web AI context limits." >&2
        echo "         Use: $0 --split <prefix>   to get per-module files." >&2
    fi
}

usage() {
    cat >&2 <<EOF
Usage:
  $0 [--no-comments] <output_file>                     Egybefüggő snapshot
  $0 [--no-comments] --split <prefix>                  Modulonkénti fájlok + <prefix>-urls.txt
  $0 [--no-comments] --only <category> <output_file>   Egy kategória kiírása
  $0 --urls [output_file]                              Csak a GitHub URL-ek listája
  $0 -h | --help                                       Ez a súgó

Kapcsolók:
  --no-comments   Teljes soros kommentek ÉS üres sorok kihagyása
                  (a sorszámok az eredeti pozíciókat mutatják)

Kategóriák (--only):
  core, parser, runner, tui, cli,
  tests-core, tests-parser, tests-runner, tests-tui, tests-cli, tests-other,
  docs, build, root

Környezeti változók:
  GITHUB_OWNER     (alapérték: krizsipeti)
  GITHUB_REPO      (alapérték: alfs-next)
  GITHUB_BRANCH    (alapérték: main)
  URL_FORMAT       blob (alapérték) | raw
  STRIP_COMMENTS   0 (alapérték) | 1  (ugyanaz, mint a --no-comments)
EOF
}

# ============================================================
# main
# ============================================================

if [ "${1:-}" = "--no-comments" ]; then
    STRIP_COMMENTS=1
    shift
fi

case "${1:-}" in
    --urls)
        [ "$#" -le 2 ] || { usage; exit 1; }
        run_urls "${2:-/dev/stdout}" ;;
    --split)
        [ "$#" -eq 2 ] || { usage; exit 1; }
        run_split "$2" ;;
    --only)
        [ "$#" -eq 3 ] || { usage; exit 1; }
        run_only "$2" "$3" ;;
    -h|--help)
        usage; exit 0 ;;
    "")
        usage; exit 1 ;;
    *)
        if [ "$#" -ne 1 ]; then usage; exit 1; fi
        run_full "$1" ;;
esac