#!/bin/sh

. /lib/functions.sh

group_exists odhcp6c || exit 0

d=/etc/odhcp6c.user.d
[ -d "$d" ] && chgrp odhcp6c "$d" && chmod g+rx "$d"

for f in /etc/odhcp6c.user "$d"/*; do
	[ -f "$f" ] && chgrp odhcp6c "$f" && chmod g+r "$f"
done

exit 0
