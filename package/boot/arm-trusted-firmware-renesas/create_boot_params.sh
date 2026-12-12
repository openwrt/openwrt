#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
NAME=${1%.*}
echo -e "\n[Creating bootparams.bin]"
# SIZE=$(stat -L --printf="%s" ${NAME}_bp.bin)
SIZE=$(stat -L --printf="%s" ${1})
SIZE_ALIGNED=$(expr $SIZE + 3)
SIZE_ALIGNED2=$((SIZE_ALIGNED & 0xFFFFFFFC))
SIZE_HEX=$(printf '%08x\n' $SIZE_ALIGNED2)
echo "  bl2.bin size=$SIZE, Aligned size=$SIZE_ALIGNED2 (0x${SIZE_HEX})"
STRING=$(echo \\x${SIZE_HEX:6:2}\\x${SIZE_HEX:4:2}\\x${SIZE_HEX:2:2}\\x${SIZE_HEX:0:2})
DIR_PATH=$(dirname $1)
printf "$STRING" > ${DIR_PATH}/bootparams.bin
for i in `seq 1 506`e ; do printf '\xff' >> ${DIR_PATH}/bootparams.bin ; done
printf '\x55\xaa' >> ${DIR_PATH}/bootparams.bin
# Combine bootparams.bin and bl2.bin into single binary
cat ${DIR_PATH}/bootparams.bin $1 > ${NAME}_bp.bin
