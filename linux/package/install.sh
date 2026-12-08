#!/usr/bin/env bash
# DLSSNR-AMD-Vulkan installer (Linux)
#
#   bash install.sh <folder with the game's exe> [route] [--model <network>] [--renodx | --no-renodx | --wilsjo2]
#                   [--dll <nvngx_dlssnr.dll or .zip>] [--lumenite [<LumeniteFX zip>] | --no-lumenite]
#
# Unreal Engine games: the folder is <project>/Binaries/Win64 (the *-Shipping.exe), not the top folder with the launcher exe.
#
# Routes:
#   optiscaler             the game has a DLSS, FSR or XeSS option: OptiScaler + this project's NR plugin (64-bit only)
#   reshade-feeder         D3D10/11/12 games without a usable upscaler: ReShade + VORT motion vectors
#   reshade-feeder-vulkan  Vulkan games, or D3D9 games (DXVK turns D3D9 into Vulkan under Proton)
#   reshade-feeder-dx9     as reshade-feeder-vulkan, plus the depth direction for old D3D9 games
#   remove                 uninstall
#   logs                   when something goes wrong: the logs, settings and a description of the system, packed into
#                          one archive in your home folder to attach to a bug report (nothing is installed or sent)
# Without a route a menu is shown.
#
# If the package has no model file, point --dll at NVIDIA's nvngx_dlssnr.dll (310.9.16 or 310.8.0, or a
# zip containing it); the model is extracted from it during installation and kept in this
# package's dlssnr-amd/, so later installs from this package (into other games too) need no --dll.
# The 310.9.16 DLL holds two models, CC_SMALL_FP8 and CC_SILVER_AARDWOLD; the 310.8.0 DLL only CC_SILVER_AARDWOLD.
#
# All four networks are installed and can be switched in game at any time (the drop-down in NR Control or on
# ReShade's Add-ons page, or Ctrl+F11 to cycle). The choice below only sets the one a game starts with ([Network] Model):
# --model CC_SMALL_FP8                  the default network of 310.9.16 (default)
# --model CC_SMALL_FP8_OPTIMIZED        this project's network: CC_SMALL_FP8 made faster; its weights are made
#                                       from CC_SMALL_FP8's model at install. Optimized layers: Quality (default) /
#                                       Performance / Ultra Performance ([CC_SMALL_FP8_OPTIMIZED] Layers in
#                                       dlssnr-amd.ini; a switch in game)
# --model CC_SILVER_AARDWOLD            the network of 310.8.0
# --model CC_SILVER_AARDWOLD_OPTIMIZED  this project's faster CC_SILVER_AARDWOLD; its weights are made from
#                                       CC_SILVER_AARDWOLD's model at install. Optimized layers: Quality / Balanced /
#                                       Performance / Ultra Performance (default) ([CC_SILVER_AARDWOLD_OPTIMIZED] Layers
#                                       in dlssnr-amd.ini; a switch in game)
# Without it, the installer asks once; Enter = CC_SMALL_FP8 (not asked when not run in a terminal: CC_SMALL_FP8).
# On the ReShade routes its int4 layers need a Vulkan layer in the launch options: the installer prints that line.
#
# The processing of the picture before and after NR (the NR network itself is the same):
# OptiScaler route:
#   --renodx     the RenoDX style (default): processed the way RenoDX's DLSS5 add-on does it.
#   --wilsjo2    the wilsjo2 style: the original processing of OptiScaler-NR (wilsjo2), ported. --no-renodx means the same.
#   With neither, the installer asks once after the network; Enter = the RenoDX style (not asked when not run in a terminal: RenoDX).
#   Later NR Control (End in game) switches it at any time. For stacking use Passes.
# ReShade routes:
#   --renodx     the RenoDX style (default), settings in [RenoDX] (on the Add-ons page).
#   --wilsjo2    the wilsjo2 style: OptiScaler-NR's (wilsjo2) settings and names ([DlssNr]), this route's own processing. --no-renodx means the same.
#   With neither, the installer asks once after the network; Enter = the RenoDX style (not asked when not run in a terminal: RenoDX).
#   Later the Add-ons page switches it ([RenoDX] Enabled, applied after a game restart). For stacking use Passes.
#
# --lumenite     (ReShade routes only) motion vectors from LumeniteFX Kernel (by Afzaal (Kaidō),
#                https://github.com/umar-afzaal/LumeniteFX, AGNYA licence). LumeniteFX is not in this package: the installer
#                downloads the version this package was tested with (f80e98d) from its author's GitHub and keeps it in this
#                package's lumenite/, so later installs do not download again; or give a LumeniteFX zip you downloaded
#                (Code > Download ZIP on its GitHub page) to install that version. The files are copied unchanged. On ReShade's Add-ons page (Motion vectors) you can switch back to VORT.
# --no-lumenite  do not install it (default): the VORT in this package. With neither, the ReShade routes ask once; Enter = no
#                (not asked when not run in a terminal: no).
#
# Every installed file is listed in dlssnr-amd-install.txt in the game folder; files of the game's it would overwrite are first moved to dlssnr-amd-backup/, and remove deletes ours and puts them back.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
# The package folder stays as shipped: no bytecode cache beside its Python scripts.
export PYTHONDONTWRITEBYTECODE=1
# The package's models: bundled, or kept there by the first --dll install. Checked by SHA256.
# CC_SILVER_AARDWOLD.bin = CC_SILVER_AARDWOLD (310.8.0, also preset 1 of 310.9.16), CC_SMALL_FP8.bin = CC_SMALL_FP8 (310.9.16's default)
pkg_model=$here/dlssnr-amd/CC_SILVER_AARDWOLD.bin
pkg_small_fp8=$here/dlssnr-amd/CC_SMALL_FP8.bin
model_sha256=2b41c888cf4155b8958c665ba64018ab0bd25c85fc71a2b6db86d0d04d1f7fbd
small_fp8_sha256=7e966e2639dbec6596aa0bac3b8761137d2c40ca8cb4aca30df7ca10043c6e33
sha_ok() { [[ -f "$1" && "$(sha256sum -- "$1" | cut -d' ' -f1)" == "$2" ]]; }
model_ok() { sha_ok "$1" "$model_sha256"; }
small_fp8_ok() { sha_ok "$1" "$small_fp8_sha256"; }

game="" route="" dll=""
lumenite="" lumenite_zip=""
# the LumeniteFX commit this package was tested with (downloaded by --lumenite without a zip)
lumenite_commit=f80e98d716ad72e12af6f7baa727bcfeb4be5094
model=""        # the network a game starts with ([Network] Model)
renodx=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --dll) dll=${2:?--dll needs a file path}; shift 2;;
        --model) model=${2:?--model needs a network name}; shift 2
            case "$model" in CC_SMALL_FP8|CC_SMALL_FP8_OPTIMIZED|CC_SILVER_AARDWOLD|CC_SILVER_AARDWOLD_OPTIMIZED) ;;
                *) echo "--model takes CC_SMALL_FP8, CC_SMALL_FP8_OPTIMIZED, CC_SILVER_AARDWOLD or CC_SILVER_AARDWOLD_OPTIMIZED" >&2
                   exit 1;; esac;;
        --renodx) renodx=1; shift;;
        --lumenite) lumenite=1
            if [[ $# -gt 1 && "$2" == *.zip ]]; then lumenite_zip=$2; shift; fi
            shift;;
        --no-lumenite) lumenite=0; shift;;
        --no-renodx|--wilsjo2) renodx=0; shift;;
        -h|--help) sed -n '2,/^# Every installed file is listed/p' "$0"; exit 0;;
        *) if [[ -z "$game" ]]; then game=$1; elif [[ -z "$route" ]]; then route=$1;
           else echo "unexpected argument: $1" >&2; exit 1; fi; shift;;
    esac
done
[[ -n "$game" ]] || { sed -n '2,/^# Every installed file is listed/p' "$0"; exit 1; }
[[ -d "$game" ]] || { echo "no such folder: $game" >&2; exit 1; }
game=$(cd -- "$game" && pwd)
manifest="$game/dlssnr-amd-install.txt"
if compgen -G "$game/*/Binaries/Win64/*.exe" > /dev/null; then
    echo "Note: this looks like the top folder of an Unreal Engine game; install into <project>/Binaries/Win64 (the *-Shipping.exe) instead." >&2
fi
bits=64; [[ -f "$here/reshade/dlssnr_amd.addon32" ]] && bits=32

exe_bits=$(python3 - "$game" <<'PY' 2>/dev/null || true
import sys, pathlib, struct
seen = set()
for exe in pathlib.Path(sys.argv[1]).glob("*.exe"):
    try:
        b = exe.read_bytes()
        pe = struct.unpack_from("<I", b, 0x3C)[0]
        seen.add({0x14C: "32", 0x8664: "64"}.get(struct.unpack_from("<H", b, pe + 4)[0], "?"))
    except Exception:
        pass
print(" ".join(sorted(seen)))
PY
)
# The game folder's exes: one bitness, both (a 32-bit launcher or helper beside the game), none, or unreadable
has32=0; has64=0
[[ " $exe_bits " == *" 32 "* ]] && has32=1
[[ " $exe_bits " == *" 64 "* ]] && has64=1
if (( has32 && has64 )); then exe_note="the game folder has both 32-bit and 64-bit exes (use the package that matches the game's own exe)"
elif (( has32 || has64 )); then exe_note="the game folder's exe is $(( has64 ? 64 : 32 ))-bit"
elif [[ -n "$exe_bits" ]]; then exe_note="the bitness of the game folder's exe could not be read"
else exe_note="no exe was found in the game folder"; fi

if [[ -z "$route" ]]; then
    echo
    echo "This is the $bits-bit package; $exe_note. Choose a route:"
    echo "  1) optiscaler             the game has a DLSS, FSR or XeSS option (OptiScaler, 64-bit only)"
    echo "  2) reshade-feeder         D3D10/11/12 game without a usable upscaler"
    echo "  3) reshade-feeder-vulkan  Vulkan game, or D3D9 game"
    echo "  4) reshade-feeder-dx9     as 3, plus the depth setting for old D3D9 games"
    echo "  5) remove                 uninstall"
    echo "  6) logs                   pack the logs for a bug report"
    read -r -p "1-6: " pick
    case "$pick" in
        1) route=optiscaler;; 2) route=reshade-feeder;; 3) route=reshade-feeder-vulkan;;
        4) route=reshade-feeder-dx9;; 5) route=remove;; 6) route=logs;;
        *) echo "invalid choice" >&2; exit 1;;
    esac
fi

# dlssnr-amd-install.txt, one line each: "F <path>" a file of ours, "D <path>" a folder all ours, "M <path>" a folder
# made for files of ours (removed on uninstall only when nothing else is left in it), "B <path>" a file or folder that
# was there before and was moved to dlssnr-amd-backup/ (put back on uninstall). Packages up to 0.1.0 wrote bare paths
# ("<path>/" a folder).
backup="$game/dlssnr-amd-backup"
record() { printf '%s\n' "$1" >> "$manifest"; }
save_existing() {   # a target that exists and was not installed by us: moved to the backup folder
    [[ -e "$game/$1" || -L "$game/$1" ]] || return 0
    mkdir -p -- "$(dirname -- "$backup/$1")"
    mv -- "$game/$1" "$backup/$1"
    record "B $1"
}
put_file() { save_existing "$2"; cp -- "$1" "$game/$2"; record "F $2"; }
# files the game (or the install, dlssnr-amd.ini) writes later: one of the name already there (another OptiScaler's log,
# a dlssnr-amd.ini put there by hand) moved aside first, as every file the installation replaces
record_logs() { local n; for n in "$@"; do save_existing "$n"; record "F $n"; done; }
put_tree() { save_existing "$2"; mkdir -p -- "$game/$2"; cp -r -- "$1"/. "$game/$2/"; record "D $2"; }
put_dir() {   # a folder others put files into too (OptiScaler/: other OptiScaler plugins in OptiScaler/plugins)
    [[ -d "$game/$1" ]] && return 0
    [[ "$1" == */* ]] && put_dir "${1%/*}"
    mkdir -- "$game/$1"; record "M $1"
}
put_files() {   # its files one by one, each recorded (and each existing one moved aside)
    local f
    put_dir "$2"
    for f in "$1"/* "$1"/.[!.]*; do
        [[ -e "$f" ]] || continue
        if [[ -d "$f" ]]; then put_files "$f" "$2/$(basename -- "$f")"; else put_file "$f" "$2/$(basename -- "$f")"; fi
    done
}
restore_saved() {   # a folder whose place has files again is merged back; a file there again stays (its copy stays saved
    local keep=$1 path=$2 f   # unless it is the same file)
    if [[ ! -e "$path" && ! -L "$path" ]]; then mv -- "$keep" "$path"; return; fi
    if [[ -f "$keep" && ! -L "$keep" && -f "$path" && ! -L "$path" ]]; then cmp -s -- "$keep" "$path" && rm -f -- "$keep"; return 0; fi
    [[ -d "$keep" && ! -L "$keep" && -d "$path" && ! -L "$path" ]] || return 0
    for f in "$keep"/* "$keep"/.[!.]*; do [[ -e "$f" || -L "$f" ]] && restore_saved "$f" "$path/$(basename -- "$f")"; done
    rmdir -- "$keep" 2>/dev/null || true
}
remove_old_optiscaler_dir() {   # OptiScaler/ as one entry (up to 0.1.0): only what those packages put there is removed -
    # OptiScaler's files by the names this package's OptiScaler has, its licences, our plugin - and folders left empty;
    # anything else (other plugins, a provider of one's own in OptiScaler/custom) stays
    local dir=$game/OptiScaler rel=$here/optiscaler/release f left
    [[ -d "$dir" ]] || return 0
    if [[ -d "$rel/OptiScaler" ]]; then
        while IFS= read -r -d '' f; do rm -f -- "$dir/$f"; done < <(cd -- "$rel/OptiScaler" && find . -type f -printf '%P\0')
    fi
    if [[ -d "$rel/Licenses" ]]; then
        while IFS= read -r -d '' f; do rm -f -- "$dir/Licenses/$f"; done < <(cd -- "$rel/Licenses" && find . -type f -printf '%P\0')
    fi
    rm -f -- "$dir/Licenses/OptiScaler_LICENSE.txt" "$dir/Licenses/OptiScaler_SOURCE.txt" "$dir/plugins/dlssnr-amd.asi"
    find "$dir" -depth -mindepth 1 -type d -empty -delete 2>/dev/null || true
    left=$(find "$dir" \( -type f -o -type l \) | wc -l)
    if (( left == 0 )); then rm -rf -- "$dir"; else echo "Kept $left file(s) in $dir that this package did not put there (other plugins, files of one's own)."; fi
}

remove_installed() {
    [[ -f "$manifest" ]] || { echo "$manifest not found, nothing to uninstall."; return; }
    local entry kind rel
    # A path whose saved original is no longer in the backup folder holds that original again (an uninstall that stopped
    # half way and is run again): it is left, never removed as this installation's file.
    declare -A back=()
    while IFS= read -r entry; do
        [[ "$entry" =~ ^B\ (.+)$ ]] && [[ ! -e "$backup/${BASH_REMATCH[1]}" && ! -L "$backup/${BASH_REMATCH[1]}" ]] && back["${BASH_REMATCH[1]}"]=1
    done < "$manifest"
    # last first: a file is removed before what it replaced is put back, a folder's files before the folder
    while IFS= read -r entry; do
        [[ -n "$entry" ]] || continue
        if [[ "$entry" =~ ^([FDMB])\ (.+)$ ]]; then kind=${BASH_REMATCH[1]}; rel=${BASH_REMATCH[2]}
        elif [[ "$entry" == */ ]]; then kind=D; rel=${entry%/}
        else kind=F; rel=$entry; fi
        case "$rel" in /*|..|../*|*/..|*/../*) echo "skipping suspicious entry: $entry" >&2; continue;; esac
        [[ "$kind" != B && -n "${back[$rel]:-}" ]] && continue
        case "$kind" in
            D) if [[ "$rel" == OptiScaler ]]; then remove_old_optiscaler_dir; else rm -rf -- "$game/$rel"; fi ;;
            F) rm -rf -- "$game/$rel" ;;
            M) rmdir -- "$game/$rel" 2>/dev/null || true ;;
            B) [[ -e "$backup/$rel" || -L "$backup/$rel" ]] && restore_saved "$backup/$rel" "$game/$rel" ;;
        esac
    done < <(tac -- "$manifest")
    rm -f -- "$manifest"
    if [[ -d "$backup" ]]; then
        if [[ -z "$(find "$backup" \( -type f -o -type l \) -print -quit)" ]]; then rm -rf -- "$backup"
        else echo "Note: files in $backup were not put back; please check them by hand."; fi
    fi
    echo "Uninstalled from $game."
}

# The logs, settings and a description of the system in one archive (the game's own folder is only read).
collect_logs() {
    local stamp tmp out f
    stamp=$(date +%Y%m%d-%H%M%S)
    tmp=$(mktemp -d)
    mkdir -p "$tmp/logs" "$tmp/settings"
    shopt -s nullglob nocaseglob
    for f in "$game"/*.log; do tail -c 20000000 -- "$f" > "$tmp/logs/$(basename -- "$f")"; done
    for f in "$game"/*.ini "$game"/dlssnr-amd-install.txt "$game"/dlssnr-amd/nr-report.txt; do
        [[ -f "$f" ]] && cp -- "$f" "$tmp/settings/" || true
    done
    for f in "$game"/*.dmp; do mkdir -p "$tmp/crash"; cp -- "$f" "$tmp/crash/"; done
    # the newest diagnostic package NR Control saved, if any (a glob, not ls: with nullglob no match would list ".")
    local newest=""
    for f in "$game"/dlssnr-amd-diag-*.zip; do [[ -z "$newest" || "$f" -nt "$newest" ]] && newest=$f; done
    [[ -n "$newest" ]] && cp -- "$newest" "$tmp/" || true
    # Proton's own logs (PROTON_LOG=1 writes ~/steam-<appid>.log) of the last two days
    for f in "$HOME"/steam-*.log; do
        [[ -n "$(find "$f" -mtime -2 2>/dev/null)" ]] && tail -c 20000000 -- "$f" > "$tmp/logs/$(basename -- "$f")" || true
    done
    shopt -u nullglob nocaseglob
    {
        echo "game: $game"; echo "package: $here"; echo "exe bits: ${exe_bits:-unknown}"; echo
        uname -a; echo
        cat /etc/os-release 2>/dev/null; echo
        command -v lspci > /dev/null && lspci -nnk 2>/dev/null | grep -A3 -E "VGA|Display|3D controller"; echo
        command -v vulkaninfo > /dev/null && vulkaninfo --summary 2>/dev/null | sed -n '/Devices:/,$p'; echo
        free -h 2>/dev/null; echo
        ls -la -- "$game"
    } > "$tmp/system.txt" 2>&1
    # the kernel's GPU messages of the last two days (a GPU reset or hang shows here)
    { journalctl -k --since "-2 days" --no-pager 2>/dev/null || dmesg 2>/dev/null; } | grep -i -E "amdgpu|drm|gpu" | tail -n 500 \
        > "$tmp/kernel.txt" || true
    out="$HOME/dlssnr-amd-logs-$stamp.tar.gz"
    tar -czf "$out" -C "$tmp" . && echo "Logs packed: $out"
    rm -rf -- "$tmp"
}

if [[ "$bits" == 64 && "$route" == optiscaler && ! -f "$here/optiscaler/release/OptiScaler.dll" ]]; then
    echo "The OptiScaler runtime is missing. Use the full DLSSNR-AMD-Vulkan-Linux-*-x86_64.tar.gz package, not the RedOtter-dlssnr-* launcher update archive." >&2
    exit 1
fi
case "$route" in
    remove) remove_installed; exit 0;;
    logs) collect_logs; exit 0;;
    optiscaler) kind=optiscaler;;
    reshade-feeder) kind=reshade;;
    reshade-feeder-vulkan) kind=vulkan;;
    reshade-feeder-dx9) kind=dx9;;
    reshade|vulkan|dx9)
        echo "unknown route: $route (this route is now called reshade-feeder$([[ "$route" == reshade ]] || echo "-$route"))" >&2; exit 1;;
    *) echo "unknown route: $route" >&2; exit 1;;
esac
# Files in dlssnr-amd-backup/ that the installation record does not name (an earlier uninstall could not put them back):
# an install would move the game's files of those names there too, over them - stopped before anything is changed.
if [[ -d "$backup" ]]; then
    named=()
    [[ -f "$manifest" ]] && while IFS= read -r entry; do [[ "$entry" =~ ^B\ (.+)$ ]] && named+=("$backup/${BASH_REMATCH[1]}"); done < "$manifest"
    while IFS= read -r -d '' item; do
        covered=0
        for n in ${named[@]+"${named[@]}"}; do [[ "$item" == "$n" || "$item" == "$n"/* ]] && { covered=1; break; }; done
        if (( ! covered )); then
            echo "$backup holds files an earlier uninstall did not put back ($item). Put them where they belong (or delete them), then install again." >&2
            exit 1
        fi
    done < <(find "$backup" -mindepth 1 \( -type f -o -type l \) -print0)
fi
if [[ "$kind" == optiscaler && ! -d "$here/optiscaler" ]]; then
    echo "The OptiScaler route is only in the 64-bit package." >&2; exit 1
fi
model_src="" small_fp8_src=""
# the extracted model is kept in the package; when it cannot be (package folder not writable?) this install goes on and the next one needs --dll again
keep() {   # <extracted file> <place in the package>
    if cp -- "$1" "$2.part" && mv -f -- "$2.part" "$2"; then
        chmod 644 -- "$2"; echo "The model is kept in $2; later installs from this package need no --dll."; return 0
    fi
    rm -f -- "$2.part"; echo "Note: the model could not be kept in $2 (package folder not writable?); the next install needs --dll again." >&2; return 1
}
if [[ -n "$dll" ]] && ! { model_ok "$pkg_model" && small_fp8_ok "$pkg_small_fp8"; }; then
    model_tmp=$(mktemp -d)
    trap 'rm -rf -- "$model_tmp"; rm -f -- "$pkg_model.part" "$pkg_small_fp8.part"' EXIT
    echo "Extracting the model from $dll ..."
    bash "$here/model-tools/extract_model.sh" "$dll" "$model_tmp"
    model_ok "$model_tmp/CC_SILVER_AARDWOLD.bin" || { echo "The extracted model has the wrong checksum; nothing was installed." >&2; exit 1; }
    keep "$model_tmp/CC_SILVER_AARDWOLD.bin" "$pkg_model" || model_src=$model_tmp/CC_SILVER_AARDWOLD.bin
    if [[ -f "$model_tmp/CC_SMALL_FP8.bin" ]]; then
        small_fp8_ok "$model_tmp/CC_SMALL_FP8.bin" || { echo "The extracted CC_SMALL_FP8 model has the wrong checksum; nothing was installed." >&2; exit 1; }
        keep "$model_tmp/CC_SMALL_FP8.bin" "$pkg_small_fp8" || small_fp8_src=$model_tmp/CC_SMALL_FP8.bin
    fi
elif model_ok "$pkg_model"; then
    :   # the package has the model; it is installed with dlssnr-amd/
elif [[ -f "$pkg_model" ]]; then
    echo "$pkg_model is damaged or from another version; extract it again with --dll." >&2; exit 1
else
    echo "The package has no model file: point --dll at nvngx_dlssnr.dll (310.9.16 - both models - or 310.8.0) or its zip." >&2
    echo "Only the first time: the extracted model is kept in this package's dlssnr-amd/ and used by later installs." >&2
    exit 1
fi
if [[ -f "$pkg_small_fp8" ]] && ! small_fp8_ok "$pkg_small_fp8"; then
    echo "$pkg_small_fp8 is damaged or from another version; delete it or extract it again with --dll." >&2; exit 1
fi
have_small_fp8=1
if [[ -z "$small_fp8_src" ]] && ! small_fp8_ok "$pkg_small_fp8"; then
    have_small_fp8=0
    echo "Note: the package has no model for CC_SMALL_FP8 (CC_SMALL_FP8.bin, in the 310.9.16 nvngx_dlssnr.dll); it is greyed out in game."
    echo "To add it, install again with --dll pointing at the 310.9.16 nvngx_dlssnr.dll or its zip."
fi
int4=0; [[ -x "$here/int4/dlssnr-int4-weights" ]] && int4=1   # both the x86_64 and the i686 package have it
small_fp8_optimized=0; [[ -f "$here/CC_SMALL_FP8_OPTIMIZED/CC_SMALL_FP8_OPTIMIZED.delta" ]] && small_fp8_optimized=1
silver_aardwold_optimized=0; [[ -f "$here/CC_SILVER_AARDWOLD_OPTIMIZED/CC_SILVER_AARDWOLD_OPTIMIZED.delta" ]] && silver_aardwold_optimized=1
# the network a game starts with: all four are installed, this only sets [Network] Model in dlssnr-amd.ini
if [[ -z "$model" ]]; then
    model=CC_SMALL_FP8; [[ $have_small_fp8 == 0 ]] && model=CC_SILVER_AARDWOLD
    if [[ -t 0 ]]; then
        echo
        echo "All four networks are installed and can be switched in game at any time (the drop-down in NR Control or on ReShade's Add-ons page, or Ctrl+F11 to cycle)."
        echo "Choose only the one a game starts with:"
        if [[ $have_small_fp8 == 1 ]]; then
            echo "  1) CC_SMALL_FP8                    the default network of 310.9.16 (default)"
        else
            echo "  1) CC_SMALL_FP8                    not available: needs the 310.9.16 nvngx_dlssnr.dll (install again with --dll)"
        fi
        if [[ $have_small_fp8 == 1 && $small_fp8_optimized == 1 ]]; then
            echo "  2) CC_SMALL_FP8_OPTIMIZED          this project's network: 1) made faster"
        elif [[ $have_small_fp8 == 1 ]]; then
            echo "  2) CC_SMALL_FP8_OPTIMIZED          not available: this package does not have it"
        else
            echo "  2) CC_SMALL_FP8_OPTIMIZED          not available: needs the 310.9.16 nvngx_dlssnr.dll (install again with --dll)"
        fi
        echo "  3) CC_SILVER_AARDWOLD              the network of 310.8.0"
        if [[ $silver_aardwold_optimized == 1 ]]; then
            echo "  4) CC_SILVER_AARDWOLD_OPTIMIZED    this project's network: 3) made faster"
        else
            echo "  4) CC_SILVER_AARDWOLD_OPTIMIZED    not available: this package does not have it"
        fi
        echo "Later: [Network] Model in dlssnr-amd.ini."
        def=1; [[ $have_small_fp8 == 0 ]] && def=3
        read -r -p "Start with which one? [1/2/3/4, Enter = $def] " pick || pick=""
        case "${pick:-$def}" in
            1) model=CC_SMALL_FP8;; 2) model=CC_SMALL_FP8_OPTIMIZED;; 3) model=CC_SILVER_AARDWOLD;;
            4) model=CC_SILVER_AARDWOLD_OPTIMIZED;;
            *) echo "invalid choice, using $def.";;
        esac
    fi
fi
if [[ ($model == CC_SMALL_FP8 || $model == CC_SMALL_FP8_OPTIMIZED) && $have_small_fp8 == 0 ]]; then
    echo "$model is not available (no CC_SMALL_FP8 model); the game starts with CC_SILVER_AARDWOLD."; model=CC_SILVER_AARDWOLD
fi
if [[ $model == CC_SILVER_AARDWOLD_OPTIMIZED && $silver_aardwold_optimized == 0 ]]; then
    echo "This package has no CC_SILVER_AARDWOLD_OPTIMIZED; games start with CC_SILVER_AARDWOLD."; model=CC_SILVER_AARDWOLD
fi
if [[ -z "$renodx" && "$kind" == optiscaler ]]; then
    renodx=1
    if [[ -t 0 ]]; then
        echo
        echo "The processing before and after NR (the NR network itself is the same):"
        echo "  1) RenoDX style: processed the way RenoDX's DLSS5 add-on does it (default)"
        echo "  2) wilsjo2 style: the original processing of OptiScaler-NR (wilsjo2), ported"
        echo "In game NR Control (End) switches it at any time."
        read -r -p "Which one? [1/2, Enter = 1] " pick || pick=""
        case "${pick:-1}" in
            1) renodx=1;; 2) renodx=0;;
            *) echo "Not a choice; 1.";;
        esac
    fi
elif [[ -z "$renodx" ]]; then
    renodx=1
    if [[ -t 0 ]]; then
        echo
        echo "The processing before and after NR (the NR network itself is the same):"
        echo "  1) RenoDX style: processed the way RenoDX's DLSS5 add-on does it (default)"
        echo "  2) wilsjo2 style: OptiScaler-NR's (wilsjo2) settings and names ([DlssNr]), this route's own processing"
        echo "In game, ReShade's Add-ons page switches it (after a game restart)."
        read -r -p "Which one? [1/2, Enter = 1] " pick || pick=""
        case "${pick:-1}" in
            1) renodx=1;; 2) renodx=0;;
            *) echo "Not a choice; 1.";;
        esac
    fi
fi
if [[ -z "$lumenite" ]]; then
    lumenite=0
    if [[ "$kind" != optiscaler && -t 0 ]]; then
        echo
        echo "LumeniteFX (optional): motion vectors from LumeniteFX Kernel (by Afzaal (Kaidō), https://github.com/umar-afzaal/LumeniteFX)."
        echo "  LumeniteFX is not in this package; with y it is downloaded from its author's GitHub (needs the internet) and installed unchanged."
        echo "  y: install and use LumeniteFX. On ReShade's Add-ons page (Motion vectors) you can switch back to VORT."
        echo "  N: do not install it; the VORT in this package, as before."
        read -r -p "Install LumeniteFX? [y/N] " pick || pick=""
        [[ "$pick" == y || "$pick" == Y ]] && lumenite=1
    fi
fi
if [[ $lumenite == 1 && "$kind" == optiscaler ]]; then
    echo "--lumenite is for the ReShade routes only (the OptiScaler route uses the game's own motion vectors)." >&2; exit 1
fi
lumenite_src=""
if [[ $lumenite == 1 ]]; then
    # LumeniteFX is fetched and its interface checked first: if anything is wrong, nothing has been installed
    feed_fx=$here/reshade/reshade-shaders/Shaders/DLSS5_Feed.fx
    if [[ -n "$lumenite_zip" ]]; then
        [[ -f "$lumenite_zip" ]] || { echo "$lumenite_zip not found" >&2; exit 1; }
        lumenite_src=$lumenite_zip
    else
        lumenite_src=$here/lumenite/LumeniteFX-$lumenite_commit.zip
        if [[ ! -f "$lumenite_src" ]]; then
            url=https://github.com/umar-afzaal/LumeniteFX/archive/$lumenite_commit.zip
            echo "Downloading LumeniteFX from its author's GitHub ($url) ..."
            mkdir -p -- "$here/lumenite"
            if ! { curl -fsSL --retry 2 -o "$lumenite_src.part" "$url" 2>/dev/null ||
                   wget -q -O "$lumenite_src.part" "$url" 2>/dev/null; }; then
                rm -f -- "$lumenite_src.part"
                echo "The download failed; nothing was installed. On https://github.com/umar-afzaal/LumeniteFX, Code > Download ZIP" >&2
                echo "downloads it; then install with --lumenite <the downloaded zip>." >&2
                exit 1
            fi
            mv -f -- "$lumenite_src.part" "$lumenite_src"
        fi
    fi
    lumenite_got=$(python3 "$here/lumenite.py" check "$lumenite_src" "$feed_fx") ||
        { echo "This LumeniteFX cannot be used (the reason is above); nothing was installed." >&2; exit 1; }
    if [[ -n "$lumenite_got" && "$lumenite_got" != "$lumenite_commit" ]]; then
        echo "Note: this LumeniteFX is commit ${lumenite_got:0:7}, not ${lumenite_commit:0:7} this package was tested with. Its interface checks passed; installing it."
    fi
fi
silver_opt_weights=0
if [[ $silver_aardwold_optimized == 1 ]]; then
    # CC_SILVER_AARDWOLD_OPTIMIZED's weights are not in the package: made here from CC_SILVER_AARDWOLD's model and the
    # package's difference file, installed only when their SHA-256 matches. When that fails the other networks are
    # installed as usual and it is greyed out in game (with the reason).
    echo "Making CC_SILVER_AARDWOLD_OPTIMIZED's weights ..."
    silver_opt_tmp=$(mktemp -d)
    trap 'rm -rf -- "$silver_opt_tmp"; [[ -n "${model_tmp:-}" ]] && rm -rf -- "$model_tmp"; rm -f -- "$pkg_model.part" "$pkg_small_fp8.part"' EXIT
    if ! python3 "$here/CC_SILVER_AARDWOLD_OPTIMIZED/delta_weights.py" apply "${model_src:-$pkg_model}" \
            "$here/CC_SILVER_AARDWOLD_OPTIMIZED/CC_SILVER_AARDWOLD_OPTIMIZED.delta" "$silver_opt_tmp/CC_SILVER_AARDWOLD_OPTIMIZED.bin" > "$silver_opt_tmp/log.txt" 2>&1; then
        cat "$silver_opt_tmp/log.txt" >&2
        echo "Note: CC_SILVER_AARDWOLD_OPTIMIZED's weights could not be made; it is not available in game. The other networks are installed as usual." >&2
    elif [[ "$(sha256sum -- "$silver_opt_tmp/CC_SILVER_AARDWOLD_OPTIMIZED.bin" | cut -d' ' -f1)" != \
            "$(cut -d' ' -f1 "$here/CC_SILVER_AARDWOLD_OPTIMIZED/CC_SILVER_AARDWOLD_OPTIMIZED.bin.sha256")" ]]; then
        echo "Note: CC_SILVER_AARDWOLD_OPTIMIZED's weights have the wrong checksum (model or package incomplete?); it is not available in game. The other networks are installed as usual." >&2
    else
        silver_opt_weights=1
    fi
fi
if [[ $silver_opt_weights == 0 && $model == CC_SILVER_AARDWOLD_OPTIMIZED ]]; then
    echo "Games start with CC_SILVER_AARDWOLD."; model=CC_SILVER_AARDWOLD
fi
silver_int4_weights=0
if [[ $int4 == 1 && $silver_opt_weights == 1 ]]; then
    # its int4 layers' weights are not in the package either: made here from CC_SILVER_AARDWOLD_OPTIMIZED's weights (just
    # made) and the package's restore tables, and installed only if their SHA-256 matches. One file for its three levels
    # with int4 layers (Balanced, Performance, Ultra Performance): made with Ultra Performance's tables, which cover the
    # others'. If that fails, it runs at Quality (the other levels are greyed out in game, with the reason).
    echo "Making the weights of CC_SILVER_AARDWOLD_OPTIMIZED's int4 layers ..."
    silver_int4_tmp=$(mktemp -d)
    trap 'rm -rf -- "$silver_int4_tmp" "$silver_opt_tmp"; [[ -n "${model_tmp:-}" ]] && rm -rf -- "$model_tmp"; rm -f -- "$pkg_model.part" "$pkg_small_fp8.part"' EXIT
    if ! "$here/int4/dlssnr-int4-weights" --network CC_SILVER_AARDWOLD_OPTIMIZED "$silver_opt_tmp/CC_SILVER_AARDWOLD_OPTIMIZED.bin" "$here/int4/dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED-ultra" "$silver_int4_tmp/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin" \
            > "$silver_int4_tmp/log.txt" 2>&1; then
        cat "$silver_int4_tmp/log.txt" >&2
        echo "Note: making the int4 layers' weights failed; CC_SILVER_AARDWOLD_OPTIMIZED runs at Quality only." >&2
    elif [[ "$(sha256sum -- "$silver_int4_tmp/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin" | cut -d' ' -f1)" != "$(cut -d' ' -f1 "$here/int4/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin.sha256")" ]]; then
        echo "Note: the int4 layers' weights have the wrong checksum (model or package incomplete?); CC_SILVER_AARDWOLD_OPTIMIZED runs at Quality only." >&2
    else
        silver_int4_weights=1
    fi
fi
small_fp8_opt_weights=0
if [[ $small_fp8_optimized == 1 && $have_small_fp8 == 1 ]]; then
    # CC_SMALL_FP8_OPTIMIZED's weights are not in the package: made here from CC_SMALL_FP8's model and the package's difference file,
    # installed only when their SHA-256 matches. When that fails the other networks are installed as usual and it is greyed out in game (with the reason).
    echo "Making CC_SMALL_FP8_OPTIMIZED's weights ..."
    small_fp8_opt_tmp=$(mktemp -d)
    trap 'rm -rf -- "$small_fp8_opt_tmp" ${silver_int4_tmp:+"$silver_int4_tmp"} ${silver_opt_tmp:+"$silver_opt_tmp"}; [[ -n "${model_tmp:-}" ]] && rm -rf -- "$model_tmp"; rm -f -- "$pkg_model.part" "$pkg_small_fp8.part"' EXIT
    if ! python3 "$here/CC_SMALL_FP8_OPTIMIZED/delta_weights.py" apply "${small_fp8_src:-$pkg_small_fp8}" \
            "$here/CC_SMALL_FP8_OPTIMIZED/CC_SMALL_FP8_OPTIMIZED.delta" "$small_fp8_opt_tmp/CC_SMALL_FP8_OPTIMIZED.bin" > "$small_fp8_opt_tmp/log.txt" 2>&1; then
        cat "$small_fp8_opt_tmp/log.txt" >&2
        echo "Note: CC_SMALL_FP8_OPTIMIZED's weights could not be made; it is not available in game. The other networks are installed as usual." >&2
    elif [[ "$(sha256sum -- "$small_fp8_opt_tmp/CC_SMALL_FP8_OPTIMIZED.bin" | cut -d' ' -f1)" != \
            "$(cut -d' ' -f1 "$here/CC_SMALL_FP8_OPTIMIZED/CC_SMALL_FP8_OPTIMIZED.bin.sha256")" ]]; then
        echo "Note: CC_SMALL_FP8_OPTIMIZED's weights have the wrong checksum (model or package incomplete?); it is not available in game. The other networks are installed as usual." >&2
    else
        small_fp8_opt_weights=1
    fi
fi
small_fp8_int4_weights=0
if [[ $int4 == 1 && $small_fp8_opt_weights == 1 ]]; then
    # its int4 layers' weights (Ultra Performance) are not in the package either: made here from CC_SMALL_FP8_OPTIMIZED's
    # weights (just made) and the package's restore tables, installed only if their SHA-256 matches. If that fails, its
    # Ultra Performance is greyed out in game (with the reason) and Performance runs.
    echo "Making the weights of CC_SMALL_FP8_OPTIMIZED's int4 layers ..."
    small_fp8_int4_tmp=$(mktemp -d)
    trap 'rm -rf -- "$small_fp8_int4_tmp" "$small_fp8_opt_tmp" ${silver_int4_tmp:+"$silver_int4_tmp"} ${silver_opt_tmp:+"$silver_opt_tmp"}; [[ -n "${model_tmp:-}" ]] && rm -rf -- "$model_tmp"; rm -f -- "$pkg_model.part" "$pkg_small_fp8.part"' EXIT
    if ! "$here/int4/dlssnr-int4-weights" --network CC_SMALL_FP8_OPTIMIZED "$small_fp8_opt_tmp/CC_SMALL_FP8_OPTIMIZED.bin" "$here/int4/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra" \
            "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4.bin" > "$small_fp8_int4_tmp/log.txt" 2>&1; then
        cat "$small_fp8_int4_tmp/log.txt" >&2
        echo "Note: making the int4 layers' weights failed; CC_SMALL_FP8_OPTIMIZED runs at Performance for Ultra Performance." >&2
    elif [[ "$(sha256sum -- "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4.bin" | cut -d' ' -f1)" != "$(cut -d' ' -f1 "$here/int4/CC_SMALL_FP8_OPTIMIZED_INT4.bin.sha256")" ]]; then
        echo "Note: the int4 layers' weights have the wrong checksum (model or package incomplete?); CC_SMALL_FP8_OPTIMIZED runs at Performance for Ultra Performance." >&2
    else
        small_fp8_int4_weights=1
        # the 1440p-class frames' own (CC_SMALL_FP8_OPTIMIZED-ultra/vit-sink): without them Ultra Performance runs as
        # Performance there
        if ! "$here/int4/dlssnr-int4-weights" --network CC_SMALL_FP8_OPTIMIZED --sink "$small_fp8_opt_tmp/CC_SMALL_FP8_OPTIMIZED.bin" "$here/int4/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED-ultra" \
                "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin" > "$small_fp8_int4_tmp/log-sink.txt" 2>&1; then
            cat "$small_fp8_int4_tmp/log-sink.txt" >&2
            echo "Note: making the int4 layers' weights for 1440p-class resolutions failed; CC_SMALL_FP8_OPTIMIZED runs at Performance there for Ultra Performance." >&2
            rm -f -- "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin"
        elif [[ "$(sha256sum -- "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin" | cut -d' ' -f1)" != "$(cut -d' ' -f1 "$here/int4/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin.sha256")" ]]; then
            echo "Note: the int4 layers' weights for 1440p-class resolutions have the wrong checksum (model or package incomplete?); CC_SMALL_FP8_OPTIMIZED runs at Performance there for Ultra Performance." >&2
            rm -f -- "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin"
        fi
    fi
fi
if [[ $small_fp8_opt_weights == 0 && $model == CC_SMALL_FP8_OPTIMIZED ]]; then
    echo "The game starts with CC_SMALL_FP8 instead."; model=CC_SMALL_FP8
fi
if [[ -f "$manifest" ]]; then
    echo "Found a previous installation, removing it first."
    remove_installed
fi
# Files an earlier uninstall could not put back are still in dlssnr-amd-backup/: an install now would move the game's
# files of those names there too, over them - stopped (the files not named by an installation record already before
# anything was changed, above; these: what this uninstall could not put back).
if [[ -d "$backup" && -n "$(find "$backup" -mindepth 1 -print -quit)" ]]; then
    echo "$backup holds files an earlier uninstall did not put back. Put them where they belong (or delete them), then install again." >&2
    exit 1
fi
if (( has32 != has64 )) && (( bits == 64 ? has32 : has64 )); then
    echo "Note: this is the $bits-bit package but the game exe is $(( has64 ? 64 : 32 ))-bit; DLLs of the other bitness will not load." >&2
fi

: > "$manifest"; record "F dlssnr-amd-install.txt"
put_tree "$here/dlssnr-amd" dlssnr-amd
[[ -n "$model_src" ]] && cp -- "$model_src" "$game/dlssnr-amd/CC_SILVER_AARDWOLD.bin"
[[ -n "$small_fp8_src" ]] && cp -- "$small_fp8_src" "$game/dlssnr-amd/CC_SMALL_FP8.bin"
[[ $small_fp8_opt_weights == 1 ]] && mv -- "$small_fp8_opt_tmp/CC_SMALL_FP8_OPTIMIZED.bin" "$game/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED.bin"
[[ $silver_opt_weights == 1 ]] && mv -- "$silver_opt_tmp/CC_SILVER_AARDWOLD_OPTIMIZED.bin" "$game/dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED.bin"

case "$kind" in
    optiscaler)
        # OptiScaler as released (its files unmodified): OptiScaler.dll as dxgi.dll, its ini, its OptiScaler\ folder;
        # its licences go into that folder (a Licenses folder of the game's own is not touched); its setup scripts are
        # not needed. Our NR plugin into OptiScaler\plugins; NR Control's probe into dlssnr-amd\ (the wilsjo2 shaders are in it).
        # OptiScaler\ file by file: other plugins in OptiScaler\plugins (OpenRR's openrr-amd.asi) stay where they are,
        # before and after our install and on uninstall.
        rel=$here/optiscaler/release
        put_file "$rel/OptiScaler.dll" dxgi.dll
        put_file "$rel/OptiScaler.ini" OptiScaler.ini
        put_files "$rel/OptiScaler" OptiScaler
        put_dir OptiScaler/Licenses
        [[ -d "$rel/Licenses" ]] && put_files "$rel/Licenses" OptiScaler/Licenses
        put_file "$here/optiscaler/OptiScaler_LICENSE.txt" OptiScaler/Licenses/OptiScaler_LICENSE.txt
        put_file "$here/optiscaler/OptiScaler_SOURCE.txt" OptiScaler/Licenses/OptiScaler_SOURCE.txt
        put_dir OptiScaler/plugins
        put_file "$here/optiscaler/asi/dlssnr-amd.asi" OptiScaler/plugins/dlssnr-amd.asi
        cp -- "$here/optiscaler/asi/nr_present_probe.exe" "$game/dlssnr-amd/"
        # vulkan-1.dll forwarding to winevulkan.dll, as Proton's own: with Proton's native Vulkan loader (which Steam
        # turns on for some games) OptiScaler's menu would not show (linux/vulkan-loader/vulkan1_forwarder.c). A
        # vulkan-1.dll the game brings itself is left alone.
        if [[ -e "$game/vulkan-1.dll" ]]; then
            echo "Note: the game folder has a vulkan-1.dll of its own; it is left as it is."
        else
            put_file "$here/optiscaler/vulkan-1.dll" vulkan-1.dll
        fi
        python3 "$here/optiscaler/patch_ini.py" "$game"
        record_logs OptiScaler.log dlssnr-amd.log dlssnr-amd.ini
        overrides="dxgi=n,b"
        ;;
    reshade)
        for f in "$here"/reshade/*; do
            name=$(basename -- "$f")
            if [[ -d "$f" ]]; then put_tree "$f" "$name"; else put_file "$f" "$name"; fi
        done
        overrides="dxgi=n,b"
        ;;
    vulkan|dx9)
        for f in "$here"/reshade/* "$here"/vulkan/*; do
            name=$(basename -- "$f")
            [[ "$name" == dxgi.dll || "$name" == ReShadePreset-d3d9.ini ]] && continue
            if [[ -d "$f" ]]; then put_tree "$f" "$name"; else put_file "$f" "$name"; fi
        done
        [[ "$kind" == dx9 ]] && cp -- "$here/vulkan/ReShadePreset-d3d9.ini" "$game/ReShadePreset.ini"
        overrides="winevulkan=n,b;vulkan-1=n,b"
        ;;
esac
[[ "$kind" != optiscaler ]] && record_logs dlssnr-amd.ini dlssnr-amd.log ReShade.log
if [[ $lumenite == 1 ]]; then
    # into reshade-shaders/ (the whole folder is recorded and removed with the rest); ReShadePreset.ini switched to LumeniteFX:
    # DLSS5_MV_PROVIDER=3, Lumenite_Kernel on (VORT off), sorted before DLSS5_Feed
    python3 "$here/lumenite.py" install "$lumenite_src" "$feed_fx" "$game/reshade-shaders"
    preset=$game/ReShadePreset.ini
    sed -i -e '/^PreprocessorDefinitions=/ s/DLSS5_MV_PROVIDER=2/DLSS5_MV_PROVIDER=3/' \
           -e '/^Techniques=/ s/vort_MotionEffects@vort_Motion\.fx/Lumenite_Kernel@lumenite_Kernel.fx/' \
           -e '/^TechniqueSorting=/ s/^TechniqueSorting=/TechniqueSorting=Lumenite_Kernel@lumenite_Kernel.fx,/' "$preset"
    grep -q '^PreprocessorDefinitions=.*DLSS5_MV_PROVIDER=3' "$preset" &&
        grep -q '^Techniques=Lumenite_Kernel@lumenite_Kernel.fx,DLSS5_Feed@DLSS5_Feed.fx' "$preset" ||
        { echo "ReShadePreset.ini could not be switched to LumeniteFX ($preset)." >&2; exit 1; }
fi
if [[ $int4 == 1 ]]; then
    # the programs that run all four networks (the int4 layers built in) replace the ReShade route's files of the same name just installed (the OptiScaler route's NR plugin runs all four as it is);
    # dlssnr-amd/int4/layer (the Vulkan layer) and each level with int4 layers (CC_SILVER_AARDWOLD_OPTIMIZED-balanced, -performance, -ultra, CC_SMALL_FP8_OPTIMIZED-ultra): network, quantisers, settings (the recovery tables *.fix.bin, *.mu.bin stay in the package); the weights made go into dlssnr-amd/
    if [[ "$kind" != optiscaler ]]; then
        for f in "$here/int4/reshade"/*; do
            name=$(basename -- "$f")
            [[ -e "$game/$name" ]] && cp -- "$f" "$game/$name"
        done
    fi
    for lv in int4 CC_SILVER_AARDWOLD_OPTIMIZED-balanced CC_SILVER_AARDWOLD_OPTIMIZED-performance CC_SILVER_AARDWOLD_OPTIMIZED-ultra \
              CC_SMALL_FP8_OPTIMIZED-ultra; do
        mkdir -p -- "$game/dlssnr-amd/$lv"
        (cd -- "$here/int4/dlssnr-amd/$lv" && find . -type f ! -name '*.fix.bin' ! -name '*.mu.bin' -print0 |
            while IFS= read -r -d '' f; do mkdir -p -- "$game/dlssnr-amd/$lv/$(dirname -- "$f")"; cp -- "$f" "$game/dlssnr-amd/$lv/$f"; done)
    done
    [[ $silver_int4_weights == 1 ]] && mv -- "$silver_int4_tmp/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin" "$game/dlssnr-amd/CC_SILVER_AARDWOLD_OPTIMIZED_INT4.bin"
    [[ $small_fp8_int4_weights == 1 ]] && mv -- "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4.bin" "$game/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4.bin"
    [[ $small_fp8_int4_weights == 1 && -f "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin" ]] &&
        mv -- "$small_fp8_int4_tmp/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin" "$game/dlssnr-amd/CC_SMALL_FP8_OPTIMIZED_INT4_SINK.bin"
fi
# dlssnr-amd.ini is put in place at install, with every setting and its description (a reinstall puts a fresh default;
# one put there by hand was moved aside with the logs' names when they were recorded)
ini_dir=$here/ini
if [[ "$kind" == optiscaler && $renodx == 1 ]]; then cp -- "$ini_dir/dlssnr-amd-optiscaler-renodx.ini" "$game/dlssnr-amd.ini"
elif [[ "$kind" == optiscaler ]]; then cp -- "$ini_dir/dlssnr-amd-optiscaler.ini" "$game/dlssnr-amd.ini"
else
    cp -- "$ini_dir/dlssnr-amd-addon.ini" "$game/dlssnr-amd.ini"
    # the RenoDX style: Enabled = 1 in the [RenoDX] section
    [[ $renodx == 1 ]] && sed -i '/^\[RenoDX\]/,/^\[/ s/^Enabled = 0$/Enabled = 1/' "$game/dlssnr-amd.ini"
fi
# LumeniteFX: MotionVectors = lumenite (the add-on sets ReShade up by it at every start)
if [[ $lumenite == 1 ]]; then
    sed -i 's/^MotionVectors=vort$/MotionVectors=lumenite/' "$game/dlssnr-amd.ini"
    grep -q '^MotionVectors=lumenite$' "$game/dlssnr-amd.ini" || { echo "dlssnr-amd.ini: could not set MotionVectors=lumenite." >&2; exit 1; }
fi
# the network a game starts with
sed -i "/^\[Network\]/,/^\[/ s/^Model = .*/Model = $model/" "$game/dlssnr-amd.ini"
grep -q "^Model = $model\$" "$game/dlssnr-amd.ini" || { echo "dlssnr-amd.ini: could not set Model = $model." >&2; exit 1; }
# The installed dlssnr-amd.ini kept: NR puts it back from there (with the choices made here) when the file is
# deleted; in dlssnr-amd/, removed with it
cp -- "$game/dlssnr-amd.ini" "$game/dlssnr-amd/dlssnr-amd.default.ini"

echo
if [[ "$kind" == optiscaler ]]; then
    echo "Installed the $route route into: $game ($([[ $renodx == 1 ]] && echo "RenoDX style" || echo "wilsjo2 style"))"
else
    echo "Installed the $route route into: $game$([[ $renodx == 1 ]] && echo " (RenoDX style)")"
fi
echo "Networks installed: $([[ $have_small_fp8 == 1 ]] && echo "CC_SMALL_FP8, ")$([[ $small_fp8_opt_weights == 1 ]] && echo "CC_SMALL_FP8_OPTIMIZED, ")CC_SILVER_AARDWOLD$([[ $silver_opt_weights == 1 ]] && echo ", CC_SILVER_AARDWOLD_OPTIMIZED$([[ $silver_int4_weights == 0 ]] && echo " (Quality only: no int4 layers)")"); the game starts with $model."
echo "Switch the network in game at any time: the drop-down in $([[ "$kind" == optiscaler ]] && echo "NR Control (End)" || echo "ReShade's Add-ons page"), or Ctrl+F11 to cycle; settings: [Network] in dlssnr-amd.ini."
# the Vulkan layer in the launch options: only the int4 layers (CC_SILVER_AARDWOLD_OPTIMIZED's, CC_SMALL_FP8_OPTIMIZED's Ultra Performance) on the ReShade routes need it (in the main launch line only when CC_SILVER_AARDWOLD_OPTIMIZED is the starting network, else printed as a line of its own);
# the OptiScaler route needs no layer (the NR plugin draws NR Control itself and adds the device extensions the int4 layers need)
launch() {   # <with the int4 layer: 0/1>
    local paths=() names=()
    [[ $1 == 1 && "$kind" != optiscaler ]] && { paths+=("$game/dlssnr-amd/int4/layer"); names+=(VK_LAYER_DLSSNR_int4); }
    if [[ ${#paths[@]} -gt 0 ]]; then
        echo "VK_ADD_LAYER_PATH=\"$(IFS=:; echo "${paths[*]}")\" VK_INSTANCE_LAYERS=$(IFS=:; echo "${names[*]}") WINEDLLOVERRIDES=\"$overrides\" %command%"
    else
        echo "WINEDLLOVERRIDES=\"$overrides\" %command%"
    fi
}
main_int4=0; [[ $model == CC_SILVER_AARDWOLD_OPTIMIZED && $silver_int4_weights == 1 ]] && main_int4=1
echo "Steam launch options:  $(launch $main_int4)"
if [[ ( $silver_int4_weights == 1 || $small_fp8_int4_weights == 1 ) && $main_int4 == 0 && "$kind" != optiscaler ]]; then
    echo "For CC_SILVER_AARDWOLD_OPTIMIZED's int4 levels and CC_SMALL_FP8_OPTIMIZED's Ultra Performance in game, use this line instead (every network can be switched to):"
    echo "                 $(launch 1)"
fi
if [[ "$kind" == optiscaler ]]; then
    echo "In game, turn on DLSS, FSR or XeSS in the game's settings. End opens NR Control (DirectX 11 / 12 and Vulkan games: every NR setting: processing, network, Passes);"
    echo "Insert opens the OptiScaler menu (upscaling and frame generation only)."
    echo "If NR Control keeps waiting for the game's upscaler, set [Spoofing] Dxgi=false in OptiScaler.ini and try again."
    echo "If colours turn green or grainy after NR (007 First Light, for example), try [Preprocess] in dlssnr-amd.ini, or press Ctrl+F10 in the game."
else
    echo "In the game, Home opens ReShade; the settings are on the Add-ons page, or edit dlssnr-amd.ini directly."
    if [[ $lumenite == 1 ]]; then
        echo "Motion vectors: LumeniteFX Kernel (by Afzaal (Kaidō), https://github.com/umar-afzaal/LumeniteFX, AGNYA licence;"
        echo "  not part of this project, installed unchanged from its author's GitHub). Motion vectors on the Add-ons page switches back to VORT;"
        echo "  when LumeniteFX cannot be used in game, VORT runs that time and dlssnr-amd.log says why."
    fi
fi
[[ "$kind" == optiscaler ]] &&
    echo "F5 takes screenshots (the same frame without and with NR) into NR Screenshots in the game folder."
if [[ "$kind" != optiscaler ]]; then
    if [[ $renodx == 1 ]]; then
        echo "Processing before and after NR: the RenoDX style ([RenoDX] Enabled = 1 in dlssnr-amd.ini), settings on the Add-ons page (that is [RenoDX])."
    else
        echo "Processing before and after NR: the wilsjo2 style ([RenoDX] Enabled = 0), settings on the Add-ons page (that is [DlssNr])."
    fi
    echo "For stacking use Passes on the Add-ons page. F5 takes screenshots (the same frame without and with NR) into NR Screenshots in the game folder."
fi
echo "Logs: dlssnr-amd.log$([[ "$kind" == optiscaler ]] && echo ", OptiScaler.log" || echo ", ReShade.log")"
echo "Uninstall:  bash install.sh \"$game\" remove"
