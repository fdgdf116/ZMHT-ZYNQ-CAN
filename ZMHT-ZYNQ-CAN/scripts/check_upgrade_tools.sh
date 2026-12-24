#!/bin/sh
# 板端只读诊断：不擦写、不修改环境、不挂载、不加锁、不创建文件。
# Diagnostic only: no erase, environment writes, mounts, locks or file creation.

printf '%s\n' '=== Upgrade tool availability (run on the Zynq board) ==='
printf 'PATH=%s\n' "$PATH"
if command -v uname >/dev/null 2>&1; then uname -a; fi
if command -v id >/dev/null 2>&1; then id; fi

for tool in sha256sum flash_erase fw_printenv fw_setenv dumpimage flashcp; do
    location=$(command -v "$tool" 2>/dev/null) || location=
    if [ -n "$location" ]; then
        printf 'FOUND       %-12s %s\n' "$tool" "$location"
    else
        location=
        for directory in /bin /sbin /usr/bin /usr/sbin /usr/local/bin /usr/local/sbin /mnt/app; do
            if [ -f "$directory/$tool" ] && [ -x "$directory/$tool" ]; then
                location=$directory/$tool
                break
            fi
        done
        if [ -n "$location" ]; then
            printf 'NOT_IN_PATH %-12s %s\n' "$tool" "$location"
        else
            printf 'MISSING     %s\n' "$tool"
        fi
    fi
done

sha=$(command -v sha256sum 2>/dev/null) || sha=
if [ -n "$sha" ]; then
    if actual=$(printf abc | "$sha" 2>&1); then
        case "$actual" in
            'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad '*)
                printf '%s\n' 'SHA256_SELF_TEST PASS';;
            *) printf 'SHA256_SELF_TEST FAIL: %s\n' "$actual";;
        esac
    else
        printf 'SHA256_SELF_TEST CANNOT_RUN: %s\n' "$actual"
    fi
fi

if command -v busybox >/dev/null 2>&1; then
    for applet in $(busybox --list 2>/dev/null); do
        case "$applet" in
            sha256sum|flash_erase|flashcp|fw_printenv|fw_setenv|dumpimage)
                printf 'BUSYBOX_APPLET %s\n' "$applet";;
        esac
    done
fi

printf '\n%s\n' '=== Runtime filesystem information ==='
for information in /proc/mtd /proc/mounts /etc/fw_env.config; do
    printf '\n%s\n' "$information"
    if [ -r "$information" ]; then cat "$information"; else printf '%s\n' 'UNAVAILABLE'; fi
done
for node in mtd0 mtd1 mtd2 mtd3 mtd4; do
    for field in type offset size erasesize; do
        information=/sys/class/mtd/$node/$field
        if [ -r "$information" ]; then
            printf '%s=' "$information"
            cat "$information"
        fi
    done
done
if command -v df >/dev/null 2>&1; then df -k; fi
printf '\n%s\n' 'Presence is not proof of a working MTD or a valid U-Boot environment configuration.'
printf '%s\n' 'flash_erase, flashcp, fw_printenv and fw_setenv were NOT executed.'
