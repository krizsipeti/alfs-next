#!/usr/bin/env bash
# Writes the text files of the alfs-next checkout into numbered snapshot files,
# each with a GitHub link, for review tools that cannot read the repository.
# See CONTRIBUTING.md ("Source snapshots for review tools") and --help.
set -euo pipefail

# ============================================================
# Configuration (environment variables override the defaults)
# ============================================================
SCRIPT_NAME=$(basename "$0")

# Output paths are relative to the caller's directory; the files are read
# from the repository root.
CALLER_DIR=$(pwd)
REPO_ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)

# Prints "<owner> <repo>" of a GitHub remote URL (https, ssh, or scp-like
# git@github.com:owner/repo.git), or nothing for another host.
github_owner_repo() {
    local url="$1" path
    case "$url" in
        git@github.com:*)           path="${url#git@github.com:}" ;;
        ssh://git@github.com/*)     path="${url#ssh://git@github.com/}" ;;
        https://github.com/*)       path="${url#https://github.com/}" ;;
        http://github.com/*)        path="${url#http://github.com/}" ;;
        *) return 0 ;;
    esac
    path="${path%.git}"
    path="${path%/}"
    case "$path" in
        */*) printf '%s %s\n' "${path%%/*}" "${path#*/}" ;;
    esac
}

ORIGIN_OWNER=""
ORIGIN_REPO=""
if origin_url=$(git -C "$REPO_ROOT" remote get-url origin 2>/dev/null); then
    read -r ORIGIN_OWNER ORIGIN_REPO < <(github_owner_repo "$origin_url"; echo) || true
fi

GITHUB_OWNER="${GITHUB_OWNER:-${ORIGIN_OWNER:-OWNER}}"
GITHUB_REPO="${GITHUB_REPO:-${ORIGIN_REPO:-alfs-next}}"
GITHUB_BRANCH="${GITHUB_BRANCH:-main}"
URL_FORMAT="${URL_FORMAT:-blob}"
STRIP_COMMENTS="${STRIP_COMMENTS:-0}"

if [ "$GITHUB_OWNER" = "OWNER" ]; then
    echo "WARNING: the origin remote is not on GitHub; set GITHUB_OWNER (and GITHUB_REPO)" \
         "for working links." >&2
fi

# ============================================================
# Helpers
# ============================================================

# Makes an output path absolute against the caller's directory.
absolute_output() {
    case "$1" in
        /*) printf '%s' "$1" ;;
        *)  printf '%s/%s' "$CALLER_DIR" "$1" ;;
    esac
}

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

# Modules: the directories of src/ that hold library or CLI code, in layer order
# where known (core, parser, runner, tui, cli), then any new one.
MODULES_CACHE=""
modules() {
    if [ -z "$MODULES_CACHE" ]; then
        MODULES_CACHE=$(find_modules)
    fi
    printf '%s\n' "$MODULES_CACHE"
}

find_modules() {
    local known="core parser runner tui cli" dir name
    local found=()
    for dir in src/*/; do
        [ -d "$dir" ] && found+=("$(basename "$dir")")
    done
    for name in $known; do
        printf '%s\n' "${found[@]}" | grep -qx "$name" && printf '%s\n' "$name"
    done
    for name in "${found[@]}"; do
        case " $known " in *" $name "*) ;; *) printf '%s\n' "$name" ;; esac
    done
}

# Lists "<module> <key>" for every header and source of every module, where
# <key> is the file name without extension, lowercased, without underscores
# (ArchiveIO.hpp -> archiveio, chown_shim.c -> chownshim).
module_file_keys() {
    local module file key
    for module in $(modules); do
        for file in include/alfs/"$module"/* src/"$module"/*; do
            [ -f "$file" ] || continue
            key=$(basename -- "$file")
            key="${key%%.*}"
            key="${key//_/}"
            printf '%s %s\n' "$module" "${key,,}"
        done
    done
}

# Module of a test file. By name first: tests/test_<name>.* belongs to the
# module with a header or source of that name (test_shell_text.cpp ->
# ShellText.hpp -> core), else to the one module whose file names contain it
# (test_resolver.cpp -> DependencyResolver.hpp -> parser). Failing that, by the
# headers it includes: the highest layer among its `#include "alfs/<module>/..."`
# lines (a runner test includes core headers too).
# Prints nothing when neither decides.
test_module_of() {
    local key module matches
    key=$(basename -- "$1")
    key="${key%%.*}"
    key="${key#test_}"
    key="${key//_/}"
    key="${key,,}"
    module=$(awk -v key="$key" '$2 == key { print $1; exit }' <<<"$MODULE_KEYS")
    if [ -z "$module" ]; then
        matches=$(awk -v key="$key" 'index($2, key) { print $1 }' <<<"$MODULE_KEYS" | sort -u)
        [ "$(printf '%s' "$matches" | grep -c .)" -eq 1 ] && module="$matches"
    fi
    if [ -z "$module" ]; then
        module=$(sed -n 's|^#include "alfs/\([a-z]*\)/.*|\1|p' "$1" |
                 awk -v order="$(modules | paste -sd' ' -)" '
                     BEGIN { n = split(order, names, " "); for (i = 1; i <= n; i++) rank[names[i]] = i }
                     ($1 in rank) && rank[$1] > best { best = rank[$1]; top = $1 }
                     END { if (top != "") print top }')
    fi
    printf '%s' "$module"
}

# Category of a repository-relative path.
category_of() {
    local rel="$1" module
    case "$rel" in
        tests/test_*)
            module=$(test_module_of "$rel")
            echo "tests-${module:-other}"; return ;;
        tests/*)                                              echo "tests-other"; return ;;
        .github/*|*.md)                                       echo "docs"; return ;;
        rules/*|cmake/*|tools/*|CMakeLists.txt|distro.example.toml)
                                                              echo "build"; return ;;
        src/main.cpp)                                         echo "cli"; return ;;
        src/*/*|include/alfs/*/*)
            module="${rel#src/}"
            module="${module#include/alfs/}"
            echo "${module%%/*}"; return ;;
    esac
    echo "root"
}

# Every category of this checkout, in output order.
categories() {
    local module
    for module in $(modules); do printf '%s\n' "$module"; done
    for module in $(modules); do printf 'tests-%s\n' "$module"; done
    printf '%s\n' tests-other docs build root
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

# Lists the files. In a Git checkout: tracked files and new files Git does not
# ignore, so outputs listed in .gitignore (distro.toml, build-plan*, rootfs, ...)
# stay out. Without Git: find, skipping build outputs.
run_find() {
    if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        git ls-files -z --cached --others --exclude-standard \
            | while IFS= read -r -d '' f; do
                  case "$f" in
                      .*|*/.*) case "$f" in .github/*) ;; *) continue ;; esac ;;
                  esac
                  case "$f" in
                      books/*|build/*|build-*/*|third_party/*|logs/*) continue ;;
                  esac
                  [ -f "$f" ] && [ ! -L "$f" ] || continue
                  printf './%s\0' "$f"
              done
        return
    fi
    find . \
        \( -type d ! -path . \( -name '.*' ! -name '.github' \
                              -o -name books -o -name build -o -name 'build-*' \
                              -o -name 'cmake-build-*' \
                              -o -name third_party -o -name logs \
                              -o -name rootfs -o -name packages -o -name 'build-plan' \) \) -prune \
        -o -type f ! -name 'build-plan*.json' ! -name '*.lock' -print0
}

# Files never collected: distro.toml (it may hold password hashes), the output
# and this script, and earlier snapshots and URL lists.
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

# Category of every collected file, by repository-relative path.
declare -A CATEGORY=()

collect_files() {
    FILES=()
    SKIPPED=()
    while IFS= read -r -d '' f; do
        is_excluded "$f" && continue
        if is_text "$f"; then
            FILES+=("$f")
            CATEGORY["${f#./}"]=$(category_of "${f#./}")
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
# File body (optionally without comments and blank lines)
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
# Header, summary, and output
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
        if [ "$scope" != "full" ] && [ "${CATEGORY[$rel]}" != "$scope" ]; then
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
            [ "${CATEGORY[$rel]}" = "$category" ] || continue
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
# Modes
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
    for cat in $(categories); do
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

list_categories() {
    OUTPUT_NAME=""
    collect_files
    local cat f count
    for cat in $(categories); do
        count=0
        for f in "${FILES[@]}"; do
            [ "${CATEGORY[${f#./}]}" = "$cat" ] && count=$((count + 1))
        done
        printf '%-16s %s files\n' "$cat" "$count"
    done
}

usage() {
    local category_list
    category_list=$(categories | paste -sd, - | sed 's/,/, /g')
    cat >&2 <<EOF
Usage:
  $0 [--no-comments] <output_file>                     One snapshot of every file
  $0 [--no-comments] --split <prefix>                  One file per category + <prefix>-urls.txt
  $0 [--no-comments] --only <category> <output_file>   One category
  $0 --urls [output_file]                              Only the GitHub links
  $0 --list-categories                                 The categories and their file counts
  $0 -h | --help                                       This help

Options:
  --no-comments   Leave out full-line comments AND blank lines
                  (line numbers stay those of the original file)

Categories (--only), derived from the directory layout and test file names:
  $category_list

Environment:
  GITHUB_OWNER     (default: owner of the origin remote; now: $GITHUB_OWNER)
  GITHUB_REPO      (default: repository of the origin remote; now: $GITHUB_REPO)
  GITHUB_BRANCH    (default: main)
  URL_FORMAT       blob (default) | raw
  STRIP_COMMENTS   0 (default) | 1  (same as --no-comments)
EOF
}

# ============================================================
# main
# ============================================================

cd "$REPO_ROOT"
MODULES_CACHE=$(find_modules)
MODULE_KEYS=$(module_file_keys)

if [ "${1:-}" = "--no-comments" ]; then
    STRIP_COMMENTS=1
    shift
fi

case "${1:-}" in
    --urls)
        [ "$#" -le 2 ] || { usage; exit 1; }
        if [ "$#" -eq 2 ]; then run_urls "$(absolute_output "$2")"; else run_urls; fi ;;
    --split)
        [ "$#" -eq 2 ] || { usage; exit 1; }
        run_split "$(absolute_output "$2")" ;;
    --only)
        [ "$#" -eq 3 ] || { usage; exit 1; }
        categories | grep -qx -- "$2" || { echo "Unknown category: $2" >&2; usage; exit 1; }
        run_only "$2" "$(absolute_output "$3")" ;;
    --list-categories)
        [ "$#" -eq 1 ] || { usage; exit 1; }
        list_categories ;;
    -h|--help)
        usage; exit 0 ;;
    "")
        usage; exit 1 ;;
    *)
        if [ "$#" -ne 1 ]; then usage; exit 1; fi
        run_full "$(absolute_output "$1")" ;;
esac