#!/bin/sh
# SPDX-License-Identifier: MIT
# Undoes install.sh: removes NVIDIA's guest driver (asked; --yes removes it, --keep-driver keeps it), puts the saved
# driver files back and removes the modprobe file. --yes asks nothing.
exec sh "$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)/install.sh" --uninstall "$@"
