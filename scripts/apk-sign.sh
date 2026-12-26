#!/bin/sh
# Program for apk --external-signer, the signature is checked by apk-verify
# 1: SSH key, or public key if the private key is in an agent, 2: message

printf '%s' "$2" | ssh-keygen -q -Y sign -n apk@openwrt.org -f "$1"
