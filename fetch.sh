#!/bin/bash
# Download the HKU monthly/annual nighttime lights dataset (1992-present).
# Safe to stop and rerun at any time: finished files are skipped and partial
# files resume. Every file is checked against its published MD5.
#
# Works with the bash 3.2 that ships with macOS. Needs curl and jq.

set -u -o pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
API=${NTL_API_URL:-https://api.figshare.com/v2/articles/31321315}
RETRIES=${NTL_RETRIES:-5}
RETRY_DELAY=${NTL_RETRY_DELAY:-30}    # seconds, multiplied by the attempt number
TAIL_TRIM=$((5 * 1024 * 1024))        # bytes a power cut may have left damaged

usage() {
  cat <<'EOF'
Usage: ./fetch.sh [options] [PATH]

  PATH                where to put the files (overrides the configured path)
  -d, --dir PATH      same as PATH
      --annual        only the yearly composites
      --monthly       only the monthly data
      --years A[-B]   only these years, e.g. 2020 or 2000-2013
      --list          show what would be selected, download nothing
      --verify        recheck the MD5 of files that were already verified
  -h, --help          show this help

The download path is taken from the first of these that is set:
  1. PATH or --dir PATH
  2. the NTL_DATA_DIR environment variable
  3. NTL_DATA_DIR in config.env (copy config.env.example to create it)
EOF
}

die() { echo "error: $*" >&2; exit 1; }

dir= kind=all from=0 to=9999 list=0 verify=0
while [ $# -gt 0 ]; do
  case $1 in
    -d|--dir)  [ $# -ge 2 ] || die "$1 needs a path"; dir=$2; shift ;;
    --annual)  kind=annual ;;
    --monthly) kind=monthly ;;
    --years)
      [ $# -ge 2 ] || die "--years needs a value"
      [[ $2 =~ ^([0-9]{4})(-([0-9]{4}))?$ ]] || die "--years takes YYYY or YYYY-YYYY"
      from=${BASH_REMATCH[1]} to=${BASH_REMATCH[3]:-${BASH_REMATCH[1]}}
      [ "$from" -le "$to" ] || die "--years: $from is after $to"
      shift ;;
    --list)    list=1 ;;
    --verify)  verify=1 ;;
    -h|--help) usage; exit 0 ;;
    -*)        usage >&2; die "unknown option: $1" ;;
    '')        die "the download path is empty" ;;
    *)         [ -z "$dir" ] || die "more than one download path: $dir and $1"
               dir=$1 ;;
  esac
  shift
done

command -v jq >/dev/null || die "jq is not installed (brew install jq)"

size_of() { wc -c < "$1" | tr -d ' '; }
md5_of()  { if command -v md5sum >/dev/null; then md5sum < "$1" | cut -d' ' -f1; else md5 -q "$1"; fi; }
gb()      { awk -v b="$1" 'BEGIN { printf "%.1f GB", b / 1e9 }'; }

# --- File list: size, md5, url, name (tab separated) -------------------------

files=$(curl -fsSL --retry 3 --connect-timeout 30 "$API/files?page_size=1000" |
  jq -r --arg kind "$kind" --argjson from "$from" --argjson to "$to" '
    sort_by(.name)[]
    | select(.name | test("^[A-Za-z0-9_][A-Za-z0-9._-]*$"))
    | (.name | capture("(?<y>(19|20)[0-9]{2})").y | tonumber) as $year
    # Monthly data is either YYYY.zip or a single ..._YYYYMM.tif
    | (if (.name | test("\\.zip$|_[0-9]{6}\\.tif$")) then "monthly" else "annual" end) as $k
    | select($year >= $from and $year <= $to and ($kind == "all" or $kind == $k))
    | [.size, (.computed_md5 // .supplied_md5), .download_url, .name] | @tsv') ||
  die "could not get the file list from $API"
[ -n "$files" ] || die "no files match that selection"

count=$(printf '%s\n' "$files" | wc -l | tr -d ' ')
total=$(printf '%s\n' "$files" | awk '{ s += $1 } END { printf "%.0f", s }')

if [ $list = 1 ]; then
  printf '%s\n' "$files" | awk -F'\t' '{ printf "%8.1f MB  %s\n", $1 / 1e6, $4 }'
  echo "$count files, $(gb "$total")"
  exit 0
fi

# --- Download folder ---------------------------------------------------------

[ -n "$dir" ] || dir=${NTL_DATA_DIR:-}
if [ -z "$dir" ] && [ -f "$SCRIPT_DIR/config.env" ]; then
  . "$SCRIPT_DIR/config.env"
  dir=${NTL_DATA_DIR:-}
fi
[ -n "$dir" ] || die "no download path set. Copy config.env.example to config.env and edit it, or run: ./fetch.sh PATH"

# Only the last folder is created. If its parent is missing, the path is
# mistyped or the external drive is not connected.
if [ ! -d "$dir" ]; then
  [ -d "$(dirname "$dir")" ] || die "$(dirname "$dir") does not exist. Is the drive connected?"
  mkdir "$dir" || die "cannot create $dir"
fi
cd "$dir" 2>/dev/null && ls . >/dev/null 2>&1 && [ -w . ] ||
  die "cannot read and write $dir. On macOS, check System Settings > Privacy & Security > Files & Folders"

VERIFIED=.fetch-verified    # "md5  name" for each file that passed its check
touch "$VERIFIED" || die "cannot write to $dir"

is_done() {  # size md5 name
  [ -f "$3" ] && [ "$(size_of "$3")" = "$1" ] || return 1
  if [ $verify = 0 ] && grep -qxF "$2  $3" "$VERIFIED"; then return 0; fi
  echo "check  $3"
  [ "$(md5_of "$3")" = "$2" ] || return 1
  grep -qxF "$2  $3" "$VERIFIED" || echo "$2  $3" >> "$VERIFIED"
}

# Returns 0 when done, 1 on failure, 2 when the server is refusing us.
download() {  # size md5 url name
  local size=$1 md5=$2 url=$3 name=$4 part=$4.part attempt=0 have code rc

  # The end of a partial file may be garbage after a power cut: drop it.
  if [ -f "$part" ]; then
    have=$(size_of "$part")
    if [ "$have" -gt "$TAIL_TRIM" ] && [ "$have" -le "$size" ]; then
      dd if=/dev/null of="$part" bs=1048576 seek=$(((have - TAIL_TRIM) / 1048576)) 2>/dev/null
    else
      rm -f "$part"
    fi
  fi

  while [ $attempt -lt "$RETRIES" ]; do
    if [ $attempt -gt 0 ]; then
      echo "       retrying in $((RETRY_DELAY * attempt))s"
      sleep $((RETRY_DELAY * attempt))
    fi
    attempt=$((attempt + 1))

    code=$(curl -fL --progress-bar -C - -o "$part" -w '%{http_code}' \
      --connect-timeout 30 --speed-limit 1000 --speed-time 60 "$url")
    rc=$?

    if [ $rc = 0 ] && [ "$code" != 200 ] && [ "$code" != 206 ]; then
      rm -f "$part"    # e.g. a 202 bot-check page instead of the file
    fi
    have=0; [ -f "$part" ] && have=$(size_of "$part")

    if [ "$have" = "$size" ]; then
      if [ "$(md5_of "$part")" = "$md5" ]; then
        mv -f "$part" "$name" || return 1
        grep -qxF "$md5  $name" "$VERIFIED" || echo "$md5  $name" >> "$VERIFIED"
        return 0
      fi
      echo "       wrong checksum, starting this file over"
      rm -f "$part"
    elif [ "$have" -gt "$size" ]; then
      echo "       file is larger than expected, starting it over"
      rm -f "$part"
    else
      echo "       incomplete (HTTP $code, curl exit $rc)"
    fi
  done
  case $code in 202|403|429) return 2 ;; esac
  return 1
}

# --- Main --------------------------------------------------------------------

echo "$count files, $(gb "$total") -> $PWD"

todo=() need=0
while IFS=$'\t' read -r size md5 url name; do
  if is_done "$size" "$md5" "$name"; then
    echo "ok     $name"
  else
    todo+=("$size"$'\t'"$md5"$'\t'"$url"$'\t'"$name")
    need=$((need + size))
    [ -f "$name.part" ] && need=$((need - $(size_of "$name.part")))
  fi
done <<< "$files"

[ ${#todo[@]} -gt 0 ] || { echo "All $count files are present and verified."; exit 0; }

free=$(($(df -Pk . | awk 'NR == 2 { print $4 }') * 1024))
[ "$free" -gt "$need" ] || die "need $(gb "$need") but only $(gb "$free") is free in $PWD"

failed=() n=0
for row in "${todo[@]}"; do
  IFS=$'\t' read -r size md5 url name <<< "$row"
  n=$((n + 1))
  echo "get    $name ($n of ${#todo[@]}, $(gb "$size"))"
  download "$size" "$md5" "$url" "$name"
  case $? in
    0) echo "ok     $name" ;;
    2) die "the server is refusing downloads (HTTP 202/403/429). Wait an hour or so, then rerun to continue." ;;
    *) failed+=("$name") ;;
  esac
done

if [ ${#failed[@]} -gt 0 ]; then
  echo "Failed: ${failed[*]}" >&2
  die "${#failed[@]} file(s) did not download. Rerun to try them again."
fi
echo "All $count files are present and verified."
