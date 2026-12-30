#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 ROCKNIX (https://github.com/ROCKNIX)

[ -z "$SYSTEM_ROOT" ] && SYSTEM_ROOT=""
[ -z "$BOOT_ROOT" ] && BOOT_ROOT="/flash"

mount -o remount,rw "$BOOT_ROOT"

if [ -d "$SYSTEM_ROOT/usr/share/bootloader/dtbs" ]; then
  echo "Updating device trees..."
  mkdir -p "$BOOT_ROOT/dtbs"
  cp -f "$SYSTEM_ROOT/usr/share/bootloader/dtbs/"*.dtb "$BOOT_ROOT/dtbs/"
fi

sync
mount -o remount,ro "$BOOT_ROOT"
