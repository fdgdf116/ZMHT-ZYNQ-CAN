#!/usr/bin/env bash
# Build in the existing Docker/PetaLinux environment; never access board Flash.
# 使用现有 Docker/PetaLinux 构建镜像，不操作板端 Flash。
set -euo pipefail

repo_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
sdk_dir=${ZMHT_SDK_DIR:-/home/wang/ZMHT-CTHT-SDK/xilinx-linux-ctht-sdk}
install_dir=${ZMHT_PETALINUX_DIR:-/home/wang/petalinux/2019.1}
tools_dir=${ZMHT_TOOLS_DIR:-/home/wang/ZMHT-Tool}
docker_image=${ZMHT_DOCKER_IMAGE:-petalinux-2019.1:ubuntu18.04}
mode=build
compact=0
while (($#)); do
    case "$1" in
        --check) mode=check ;;
        --prepare-only) mode=prepare ;;
        --compact-artifacts) compact=1 ;;
        -h|--help)
            printf '%s\n' \
                'Usage: bash scripts/build_flash_image.sh [--check|--prepare-only] [--compact-artifacts]' \
                'Default: stage managed recipes, incrementally build image.ub, verify dumpimage.' \
                '--compact-artifacts: omit ext3/ext4/jffs2 and redundant compression outputs only.' \
                'Existing runtime packages, boot configuration and application logic are preserved.' \
                'Environment: ZMHT_SDK_DIR, ZMHT_PETALINUX_DIR, ZMHT_TOOLS_DIR, ZMHT_DOCKER_IMAGE'
            exit 0 ;;
        *) printf 'Unknown option: %s\n' "$1" >&2; exit 2 ;;
    esac
    shift
done

project_dir="$sdk_dir/zynq_flash"
for path in "$project_dir/project-spec/meta-user/conf/layer.conf" \
            "$install_dir/settings.sh"; do
    [[ -f "$path" ]] || { printf 'Missing: %s\n' "$path" >&2; exit 1; }
done
[[ -d "$tools_dir" ]] || { printf 'Missing: %s\n' "$tools_dir" >&2; exit 1; }
command -v docker >/dev/null
docker image inspect "$docker_image" >/dev/null
if [[ "$mode" == check ]]; then
    printf 'Environment found. Project: %s\nDocker image: %s\n' "$project_dir" "$docker_image"
    exit 0
fi

exec 9>"$project_dir/.zmht-image-build.lock"
flock -n 9 || { printf 'Another managed image build is running.\n' >&2; exit 1; }
meta_user="$project_dir/project-spec/meta-user"
backup_dir="$project_dir/zmht-upgrade-build/recipe-backups/$(date +%Y%m%d-%H%M%S)-$$"
# Only update our managed recipe paths; retain a backup before changing content.
# 仅更新本工具管理的配方，覆盖前保留旧内容。
while IFS= read -r -d '' source; do
    relative=${source#"$repo_dir/deployment/petalinux/"}
    target="$meta_user/$relative"
    if ! cmp -s "$source" "$target"; then
        if [[ -e "$target" ]]; then
            mkdir -p "$backup_dir/$(dirname "$relative")"
            cp -p -- "$target" "$backup_dir/$relative"
        fi
        mkdir -p "$(dirname "$target")"
        cp -- "$source" "$target"
    fi
done < <(find "$repo_dir/deployment/petalinux" -type f -name '*.bbappend' -print0)

compact_path="$meta_user/recipes-core/zmht-upgrade-tools/zmht-compact.inc"
if [[ "$compact" == 1 ]]; then
    printf '%s\n' 'IMAGE_FSTYPES = "cpio cpio.gz cpio.gz.u-boot tar.gz"' > "$compact_path"
elif [[ -f "$compact_path" ]]; then
    mkdir -p "$backup_dir"
    mv -- "$compact_path" "$backup_dir/zmht-compact.inc"
fi
printf 'Managed recipes prepared: %s\n' "$meta_user"
[[ "$mode" == prepare ]] && exit 0

output_dir="$project_dir/zmht-upgrade-build/releases/$(date +%Y%m%d-%H%M%S)-$$"
mkdir -p "$output_dir"
if [[ -f "$project_dir/images/linux/rootfs.manifest" ]]; then
    cp -- "$project_dir/images/linux/rootfs.manifest" "$output_dir/rootfs-before.manifest"
fi
if [[ -f "$project_dir/images/linux/image.ub" ]]; then
    cp -- "$project_dir/images/linux/image.ub" "$output_dir/image-before.ub"
fi
# Source and tools are read-only. The project and PetaLinux caches are writable.
docker run --rm --init --hostname petalinux-zmht-build \
    --mount "type=bind,src=$sdk_dir,dst=/workspace/sdk" \
    --mount "type=bind,src=$install_dir,dst=/opt/petalinux/2019.1" \
    --mount "type=bind,src=$tools_dir,dst=$tools_dir,readonly" \
    --mount "type=bind,src=$repo_dir,dst=/workspace/source,readonly" \
    "$docker_image" bash /workspace/source/scripts/petalinux_build_inner.sh \
    2>&1 | tee "$output_dir/build.log"

python3 "$repo_dir/scripts/verify_flash_rootfs.py" \
    "$project_dir/images/linux" "$install_dir" "$output_dir/rootfs-before.manifest" \
    | tee "$output_dir/verification.txt"
for name in image.ub rootfs.manifest; do
    cp -- "$project_dir/images/linux/$name" "$output_dir/$name"
done
(cd "$output_dir" && sha256sum image.ub rootfs.manifest > SHA256SUMS)
printf '\nVerified image: %s/image.ub\n' "$output_dir"
printf '%s\n' 'BOOT.BIN is not repackaged or released by this command. No board Flash was modified.'
