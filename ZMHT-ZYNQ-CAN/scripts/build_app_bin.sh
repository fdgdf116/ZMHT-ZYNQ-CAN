#!/usr/bin/env bash
# 编译融合程序并生成独立应用分区。 Build only the JFFS2 application image.
set -euo pipefail
cd "$(dirname "$0")/.."
sdk=${ZMHT_SDK_DIR:-/home/wang/ZMHT-CTHT-SDK/xilinx-linux-ctht-sdk}
base=${ZMHT_DEPLOY_DIR:-/home/wang/ZMHT-CTHT-SDK/analysis/zynq-flash}
tools=/home/wang/ZMHT-Tool
utils="$sdk/zynq_flash/build/tmp/sysroots-components/x86_64/mtd-utils-native/usr/sbin"
loader=/lib64/ld-linux-x86-64.so.2
mkdir -p artifacts
out=$(mktemp -d "$PWD/artifacts/app-$(date +%Y%m%d-%H%M%S)-XXXXXX")
root="$out/root"
mkdir -p "$out/build" "$root/drivers"
docker run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$PWD:/workspace/can:ro" -v "$tools:$tools:ro" -v "$out/build:/build" \
    -w /build petalinux-2019.1:ubuntu18.04 bash -ec \
    'cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON /workspace/can && cmake --build . -- -j4'
install -m 755 "$out/build/"{tcp_server_can,zynq-upgrade-confirm} "$root/"
install -m 755 scripts/start_combined.sh "$root/start_app.sh"
install -m 755 "$base/app-deploy/devmem.sh" scripts/collect_runtime_diagnostics.sh "$root/"
install -m 644 "$base/app-deploy/drivers/"{zmuav_axican,zmuav_pl2ps_irq}.ko "$root/drivers/"
install -m 644 deployment/drivers/zmuav_wrmem.ko "$root/drivers/"
install -m 644 "$base/runtime-libs/"{libstdc++.so.6,libgcc_s.so.1} "$root/"
for script in "$root"/*.sh; do sh -n "$script"; done
# Yocto tools have a container-specific interpreter. Run with host loader.
# 先生成小节点，再按原 NOR 的 4096 字节边界排布。
"$loader" "$utils/mkfs.jffs2" -l -U -e 8192 -s 2048 -m none -r "$root" -o "$out/nodes.jffs2"
python3 scripts/layout_app_jffs2.py "$out/nodes.jffs2" "$out/app.part" "$root"
"$loader" "$utils/jffs2dump" -c "$out/app.part" > "$out/inspection.log" 2>&1
if grep -Eiw 'wrong|bad|error|invalid|unknown|mismatch' "$out/inspection.log"; then exit 1; fi
mv "$out/app.part" "$out/app.bin"
(cd "$out" && sha256sum app.bin root/*.* root/tcp_server_can root/zynq-upgrade-confirm root/drivers/*.ko | tee SHA256SUMS)
echo "Verified: $out/app.bin"
