#!/bin/sh
# SPDX-License-Identifier: MIT
# Source-only library for the version policy of the driver build step. It has
# no top-level side effects; source it and call the functions. Every function
# returns 0 on success and 3 on refusal, and writes the reason to stderr.
#
# The policy is one rule: a host driver is admitted by its major release, and every build of that
# major is built. Nothing here knows a build, a digest or a table: the patch tool finds each site
# by its code window and refuses by name when one is not there exactly once.
#
# GS_ADMITTED_MAJOR
#   The one major release this release builds (R580). It is the only place the shell names it.
#
# gs_source_version DIR [KERNEL]
#   Prints the one version an extracted host tree declares (DIR, or DIR/kernel when it is
#   a package root). KERNEL names the kernel tree inside DIR that is built (kernel/ of a
#   package root); DIR's .manifest and version.mk must then agree with it.
#   It only reads; it needs no scratch directory.
#
# gs_host_family VERSION
#   Admits a host version of the admitted major release (the number before the first dot) and
#   refuses (return 3) any other, naming the version and the family that is built.
#
# gs_detect_identity ROLE INPUT WORK
#   ROLE is host, second or public. INPUT is an extracted directory, a vGPU or
#   guest .run package (host, second) or a public source tarball or directory
#   (public). WORK is an existing private scratch directory. Prints
#   version=<v> and kind=<host|grid-guest|consumer|public>. The version comes
#   from package metadata and source definitions, never the file name. A .run
#   is unpacked by running its own installer with --extract-only inside WORK;
#   only pass a package you trust.
#
# gs_package_notice FILE [NAME]
#   Says on stderr that a .run package is a shell script and is run to extract it. NVIDIA's
#   host packages have no pinned digest: the user supplies them. NAME is the file the copy FILE
#   was made from, for the message.
#
# gs_preflight PATCHER OBJECT PLUGIN WORK [ADA [ADAHOST [BLACKWELL [ROWS [GRCAPS]]]]]
#   Runs every required revision through PATCHER in a scratch directory under
#   WORK and discards the outputs. Prints one block per revision (stage= then
#   the patcher's key=value lines). A nonzero patcher exit, or a result block
#   that does not carry the revision, the input digest and the output digest
#   of the actual byte patch, refuses the whole attempt (return 3) and prints
#   the patcher's own reason on stderr. ADAHOST 1 (it needs ADA 1) adds the
#   ada-placement row after the plain chain, and ADA 1 the ada-slot row after
#   it. GRCAPS 1 adds the plugin row plugin-gr-caps, which is left out when the
#   plugin already reports patched=1 for it. ROWS are the type-table rows of
#   the build (space separated), applied to the object after the Blackwell
#   rows. It never changes an installed file.
#
# gs_version_fields H S P DISPLAY CUDA HOST_SHA SECOND_SHA PUBLIC_SHA
#   Prints the version field lines for the driver-build record. Pass none for
#   an absent S, P or digest. For a display build P is the public source
#   version and PUBLIC_SHA is none, because no whole-file digest of that
#   source is recorded. Pipe through gs_record_emit.
#
# gs_record_module NAME STAMP SHA256
#   Prints the per-module stamp and digest fields; '-' in NAME becomes '_'.
#
# gs_record_emit
#   Reads candidate key=value lines on stdin, rejects malformed lines and
#   duplicate keys, and prints the accepted record. Redirect it to the record
#   file. Values are data and are never evaluated.
#
# gs_record_read FILE
#   Prints the validated record and then record_state=recorded, or
#   record_state=not-recorded when a field this policy writes is absent.
#
# gs_sha256 FILE
#   Prints the whole-file SHA-256, or refuses.

GS_VERSION_POLICY=0.5.0
GS_ADMITTED_MAJOR=580

_gs_refuse() {
    printf 'version policy: %s\n' "$*" >&2
    return 3
}

# gs_record_get FILE KEY
#   Prints the value of KEY in a record or a journal (key=value lines); nothing when the key is
#   absent. A key that is not a field name is refused, so a name taken from a file cannot become
#   part of a pattern.
gs_record_get() {
    case $2 in
        ''|*[!a-z0-9_]*) _gs_refuse "invalid record field: $2"; return 3 ;;
    esac
    sed -n "s/^$2=//p" "$1"
}

# gs_record_modules FILE
#   Prints the modules a record or a journal names, one per line, as they appear in its field
#   names ('-' is '_').
gs_record_modules() {
    sed -n 's/^module_\([a-z0-9_]*\)_path=.*/\1/p' "$1"
}

gs_sha256() {
    [ "$#" -eq 1 ] && [ -f "$1" ] && [ -r "$1" ] || { _gs_refuse "unreadable input: $1"; return 3; }
    _gs_sum=$(sha256sum -- "$1") || { _gs_refuse "cannot hash: $1"; return 3; }
    printf '%s\n' "${_gs_sum%% *}"
}

# Print the one version the input declares, or refuse when it declares none or
# more than one. The caller has already chosen $root and $kernel. Nothing is written.
_gs_read_version() {
    _gs_root=$1
    _gs_kernel=$2
    _gs_versions=
    if [ -f "$_gs_root/.manifest" ]; then
        [ -r "$_gs_root/.manifest" ] || { _gs_refuse "unreadable manifest: $_gs_root/.manifest"; return 3; }
        _gs_found=$(awk 'NR == 2 { gsub(/^[ \t]+|[ \t\r]+$/, ""); if ($0 ~ /^[0-9]+\.[0-9]+(\.[0-9]+)+$/) print; else exit 1 }' \
            "$_gs_root/.manifest") || { _gs_refuse "invalid manifest version: $_gs_root/.manifest"; return 3; }
        _gs_versions=$_gs_found
    fi
    for _gs_file in "$_gs_root/version.mk" "$_gs_kernel/Kbuild"; do
        [ -e "$_gs_file" ] || continue
        [ -r "$_gs_file" ] || { _gs_refuse "unreadable version definition: $_gs_file"; return 3; }
        _gs_found=$(awk '/^[ \t]*NVIDIA_(NVID_)?VERSION[ \t]*[:?+]?=/ || /-DNV_VERSION_STRING=/ {
                 line = $0; gsub(/\\/, "", line); gsub(/"/, "", line);
                 if (match(line, /[0-9]+\.[0-9]+(\.[0-9]+)+/)) print substr(line, RSTART, RLENGTH); else exit 1
             }' "$_gs_file") || { _gs_refuse "invalid version definition: $_gs_file"; return 3; }
        _gs_versions="$_gs_versions
$_gs_found"
    done
    _gs_unique=$(printf '%s\n' "$_gs_versions" | sed '/^$/d' | sort -u) ||
        { _gs_refuse 'cannot read version definitions'; return 3; }
    [ -n "$_gs_unique" ] && [ "$(printf '%s\n' "$_gs_unique" | wc -l)" -eq 1 ] ||
        { _gs_refuse "missing or contradictory versions in $1"; return 3; }
    printf '%s\n' "$_gs_unique"
}

gs_source_version() {
    [ "$#" -ge 1 ] && [ "$#" -le 2 ] && [ -d "$1" ] || { _gs_refuse "not a source directory: ${1:-}"; return 3; }
    if [ "$#" -eq 2 ]; then
        [ -d "$2" ] || { _gs_refuse "not a source directory: $2"; return 3; }
        _gs_read_version "$1" "$2"
    elif [ -d "$1/kernel" ]; then
        _gs_read_version "$1" "$1/kernel"
    else
        _gs_read_version "$1" "$1"
    fi
}

gs_host_family() {
    [ "$#" -eq 1 ] || { _gs_refuse 'a family check takes one version'; return 3; }
    case $1 in
        ''|.*|*[!0-9.]*) _gs_refuse "not a driver version: $1"; return 3 ;;
    esac
    [ "${1%%.*}" = "$GS_ADMITTED_MAJOR" ] ||
        _gs_refuse "the host driver $1 belongs to the R${1%%.*} family, and this release builds for the R$GS_ADMITTED_MAJOR family only. Install a vGPU host driver of the R$GS_ADMITTED_MAJOR family and run this again"
}

gs_package_notice() {
    printf 'Notice: %s is a shell script and is run to extract it, so use only a package you trust.\n' "${2:-$1}" >&2
}

gs_detect_identity() (
    [ "$#" -eq 3 ] || { _gs_refuse 'identity requires role, input and work directory'; exit 3; }
    role=$1 input=$2 work=$3
    case $role in
        host|second|public) ;;
        *) _gs_refuse "unknown identity role: $role"; exit 3 ;;
    esac
    [ -d "$work" ] || { _gs_refuse "work directory missing: $work"; exit 3; }
    [ -r "$input" ] || { _gs_refuse "unreadable input: $input"; exit 3; }
    temp=$(mktemp -d "$work/identity.XXXXXXXX") || { _gs_refuse 'cannot create identity scratch directory'; exit 3; }
    trap 'rm -rf -- "$temp"' EXIT HUP INT TERM
    if [ -d "$input" ]; then
        root=$input
    elif [ "$role" = public ]; then
        [ -f "$input" ] || { _gs_refuse "not a source archive: $input"; exit 3; }
        tar -tf "$input" >"$temp/list" 2>/dev/null || { _gs_refuse "unreadable source archive: $input"; exit 3; }
        awk '/(^|\/)version\.mk$/ { print }' "$temp/list" >"$temp/names" ||
            { _gs_refuse "cannot read the archive listing: $input"; exit 3; }
        [ "$(wc -l <"$temp/names")" -eq 1 ] || { _gs_refuse "source archive must hold exactly one version.mk: $input"; exit 3; }
        name=$(cat "$temp/names")
        tar -xOf "$input" -- "$name" >"$temp/version.mk" 2>/dev/null ||
            { _gs_refuse "cannot read the source version: $input"; exit 3; }
        root=$temp
    else
        [ -f "$input" ] || { _gs_refuse "not a package: $input"; exit 3; }
        case $input in /*) ;; *) input=$(CDPATH='' cd -- "$(dirname -- "$input")" && pwd)/$(basename -- "$input") ||
            { _gs_refuse "cannot resolve the package path: $input"; exit 3; } ;; esac
        # The file that is run is a copy in this scratch directory, which nobody else can write to.
        package=$temp/package/${input##*/}
        mkdir "$temp/package" "$temp/extracted" && cp -P -- "$(readlink -f -- "$input")" "$package" &&
            [ -f "$package" ] && [ ! -L "$package" ] ||
            { _gs_refuse "cannot copy the package: $input"; exit 3; }
        gs_package_notice "$package" "$input"
        ( cd "$temp/extracted" && sh "$package" --extract-only ) >"$temp/extract.log" 2>&1 ||
            { _gs_refuse "package extraction failed: $input"; exit 3; }
        found=0
        for candidate in "$temp"/extracted/*/; do
            [ -d "$candidate" ] || continue
            found=$((found + 1))
            root=${candidate%/}
        done
        [ "$found" -eq 1 ] || { _gs_refuse "package extraction produced $found directories: $input"; exit 3; }
    fi
    kernel=$root
    [ ! -d "$root/kernel" ] || kernel=$root/kernel
    if [ "$role" = public ] && [ -f "$root/.manifest" ]; then
        _gs_refuse "public source must be source, not a binary package: $input"
        exit 3
    fi
    version=$(_gs_read_version "$root" "$kernel") || exit 3
    kind=$role
    if [ "$role" != public ]; then
        file=$kernel/conftest.sh
        [ -r "$file" ] || { _gs_refuse "missing package kind metadata: $file"; exit 3; }
        flags=$(awk '/^[ \t]*(VGX_KVM_BUILD|VGX_BUILD|GRID_BUILD)[ \t]*=[ \t]*1([ \t]*|[ \t]*#.*)$/ { sub(/=.*/, ""); gsub(/[ \t]/, ""); print }' "$file" | sort -u) ||
            { _gs_refuse "cannot read package kind metadata: $file"; exit 3; }
        case $flags in
            VGX_KVM_BUILD|VGX_BUILD) kind=host ;;
            GRID_BUILD) kind=grid-guest ;;
            '') kind=consumer ;;
            *) _gs_refuse "contradictory package kind metadata: $file"; exit 3 ;;
        esac
        case $role:$kind in
            host:host|second:grid-guest|second:consumer) ;;
            *) _gs_refuse "package is $kind, which the $role input does not accept: $input"; exit 3 ;;
        esac
    fi
    printf 'version=%s\nkind=%s\n' "$version" "$kind"
)

gs_version_fields() (
    [ "$#" -eq 8 ] || { _gs_refuse 'version fields require eight arguments'; exit 3; }
    h=$1 s=$2 p=$3 display=$4 cuda=$5 host_sha=$6 second_sha=$7 public_sha=$8
    case $display:$cuda in
        0:0|0:1|1:0|1:1) ;;
        *) _gs_refuse "invalid feature flags: display=$display host_cuda=$cuda"; exit 3 ;;
    esac
    [ -n "$h" ] || { _gs_refuse 'missing host version'; exit 3; }
    [ -n "$s" ] || s=none
    [ -n "$p" ] || p=none
    [ -n "$host_sha" ] || host_sha=none
    [ -n "$second_sha" ] || second_sha=none
    [ -n "$public_sha" ] || public_sha=none
    printf 'driver_version=%s\ndriver_version_policy=%s\n' "$h" "$GS_VERSION_POLICY"
    printf 'driver_second_version=%s\ndriver_public_version=%s\n' "$s" "$p"
    printf 'host_sha256=%s\nsecond_sha256=%s\npublic_sha256=%s\n' "$host_sha" "$second_sha" "$public_sha"
    printf 'display=%s\nhost_cuda=%s\n' "$display" "$cuda"
)

gs_record_module() {
    [ "$#" -eq 3 ] || { _gs_refuse 'module fields require name, stamp and digest'; return 3; }
    name=$(printf '%s' "$1" | tr '-' '_')
    case $name in
        ''|*[!a-z0-9_]*) _gs_refuse "invalid module name: $1"; return 3 ;;
    esac
    [ -n "$2" ] && [ -n "$3" ] || { _gs_refuse "module $1 needs a stamp and a digest"; return 3; }
    printf 'module_%s_stamp=%s\nmodule_%s_sha256=%s\n' "$name" "$2" "$name" "$3"
}

gs_record_emit() {
    awk '
        BEGIN { FS = "=" }
        {
            if (index($0, sprintf("%c", 13))) exit 1
            if ($0 !~ /^[a-z][a-z0-9_]*=/) exit 1
            if ($1 in seen) exit 1
            seen[$1] = 1
            print
        }' || { _gs_refuse 'invalid build record'; return 3; }
}

gs_record_read() (
    [ "$#" -eq 1 ] || { _gs_refuse 'record read requires one file'; exit 3; }
    [ -f "$1" ] && [ -r "$1" ] || { _gs_refuse "unreadable build record: $1"; exit 3; }
    data=$(gs_record_emit <"$1") || exit 3
    [ -z "$data" ] || printf '%s\n' "$data"
    if printf '%s\n' "$data" | awk '
        /^driver_version=.+$/ { v = 1 }
        /^driver_version_policy=.+$/ { p = 1 }
        END { exit !(v && p) }'; then
        printf 'record_state=recorded\n'
    else
        printf 'record_state=not-recorded\n'
    fi
)

gs_preflight() (
    [ "$#" -ge 4 ] && [ "$#" -le 10 ] || { _gs_refuse 'preflight requires patcher, object, plugin and work, and may name the Ada flag, the Ada host-use flag, the Blackwell VF count, the type-table rows, the gr-caps flag and the display-idx39 flag'; exit 3; }
    patcher=$1 object=$2 plugin=$3 work=$4 ada=${5:-0} adahost=${6:-0} blackwell=${7:-0} rows=${8:-} grcaps=${9:-0} idx39=${10:-0}
    case $grcaps:$idx39 in
        0:0|0:1|1:0|1:1) ;;
        *) _gs_refuse "invalid gr-caps or display-idx39 flag: $grcaps, $idx39"; exit 3 ;;
    esac
    case $ada:$adahost in
        0:0|1:0|1:1) ;;
        *) _gs_refuse "invalid Ada flags: $ada (Ada selected) and $adahost (Ada host use)"; exit 3 ;;
    esac
    # The Blackwell count is a decimal; the patcher holds its range (1 to GS_VFS_MAX of include/gs_devices.h, the CLI's one limit).
    case $blackwell in
        0|[1-9]|[1-9][0-9]) ;;
        *) _gs_refuse "invalid Blackwell VF count: $blackwell"; exit 3 ;;
    esac
    for row in $rows; do
        case $row in
            -*|*[!a-z0-9-]*) _gs_refuse "invalid type-table row: $row"; exit 3 ;;
        esac
    done
    [ -x "$patcher" ] || { _gs_refuse "patcher not executable: $patcher"; exit 3; }
    [ -f "$object" ] && [ -r "$object" ] || { _gs_refuse "object input unreadable: $object"; exit 3; }
    [ -f "$plugin" ] && [ -r "$plugin" ] || { _gs_refuse "plugin input unreadable: $plugin"; exit 3; }
    [ -d "$work" ] || { _gs_refuse "work directory missing: $work"; exit 3; }
    temp=$(mktemp -d "$work/preflight.XXXXXXXX") || { _gs_refuse 'cannot create preflight scratch directory'; exit 3; }
    trap 'rm -rf -- "$temp"' EXIT HUP INT TERM
    failed=0
    obj=$object
    plug=$plugin
    obj_failed=
    plug_failed=
    # A plugin row that the plugin carries already is not applied again.
    plugin_row_patched() {
        [ "$("$patcher" ada inspect "$plug" --row "$1" 2>/dev/null | sed -n 's/^patched=//p')" = 1 ]
    }
    for stage in scheduler module-gate vf-count ada-placement ada-slot blackwell-vf-count-1 blackwell-vf-count-2 $rows display-idx39 plugin-gr-caps; do
        case $stage in
            ada-placement) [ "$adahost" = 1 ] || continue ;;
            ada-slot) [ "$ada" = 1 ] || continue ;;
            blackwell-vf-count-*) [ "$blackwell" != 0 ] || continue ;;
            display-idx39) [ "$idx39" = 1 ] || continue ;;
            plugin-gr-caps) [ "$grcaps" = 1 ] && ! plugin_row_patched plugin-gr-caps || continue ;;
        esac
        case $stage in
            plugin-*) source=$plug prior=$plug_failed ;;
            *) source=$obj prior=$obj_failed ;;
        esac
        if [ -n "$prior" ]; then
            printf 'preflight %s: skipped after %s failed\n' "$stage" "$prior" >&2
            continue
        fi
        output=$temp/$stage.out
        rc=0
        is_row=0
        case " $rows " in *" $stage "*) is_row=1 ;; esac
        if [ "$is_row" -eq 1 ]; then
            "$patcher" ada apply "$source" "$output" --row "$stage" >"$temp/result" 2>"$temp/error" || rc=$?
        else
            case $stage in
                scheduler) "$patcher" apply "$source" "$output" >"$temp/result" 2>"$temp/error" || rc=$? ;;
                blackwell-vf-count-*) "$patcher" ada apply "$source" "$output" --row "$stage" --vf-count "$blackwell" >"$temp/result" 2>"$temp/error" || rc=$? ;;
                ada-slot|display-idx39|plugin-*) "$patcher" ada apply "$source" "$output" --row "$stage" >"$temp/result" 2>"$temp/error" || rc=$? ;;
                *) "$patcher" ada apply "$source" "$output" >"$temp/result" 2>"$temp/error" || rc=$? ;;
            esac
        fi
        if [ "$rc" -ne 0 ]; then
            printf 'preflight %s: ' "$stage" >&2
            if [ -s "$temp/error" ]; then
                cat "$temp/error" >&2
            else
                printf 'anchor %s: patch command failed with exit %s\n' "$stage" "$rc" >&2
            fi
            failed=1
            case $stage in
                plugin-*) plug_failed=$stage ;;
                *) obj_failed=$stage ;;
            esac
            continue
        fi
        input_hash=$(gs_sha256 "$source") || exit 3
        [ -f "$output" ] && [ -r "$output" ] || {
            printf 'anchor %s.output: the patch command wrote no output\n' "$stage" >&2
            failed=1
            case $stage in plugin-*) plug_failed=$stage ;; *) obj_failed=$stage ;; esac
            continue
        }
        output_hash=$(gs_sha256 "$output") || exit 3
        if ! awk -F= -v rev="$stage" -v ih="$input_hash" -v oh="$output_hash" '
            $1 == "revision" { r++; if ($2 != rev) bad = 1 }
            $1 == "input_sha256" { i++; if ($2 != ih) bad = 1 }
            $1 == "output_sha256" { o++; if ($2 != oh) bad = 1 }
            END { exit !(r == 1 && i == 1 && o == 1 && !bad) }' "$temp/result"; then
            printf 'anchor %s.contract: the result of the patch tool does not match the byte patch, the input digest or the output digest\n' "$stage" >&2
            failed=1
            case $stage in plugin-*) plug_failed=$stage ;; *) obj_failed=$stage ;; esac
            continue
        fi
        printf 'stage=%s\n' "$stage"
        cat "$temp/result"
        case $stage in
            plugin-*) plug=$output ;;
            *) obj=$output ;;
        esac
    done
    if [ "$failed" -ne 0 ]; then
        _gs_refuse 'preflight refused: the patch tool refused a revision, its reason is above; nothing was installed'
        exit 3
    fi
)
