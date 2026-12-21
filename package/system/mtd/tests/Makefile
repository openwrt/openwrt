.PHONY: check clean

check: mtd-read-test
	@for mode in error initial-error after-block eof eintr again; do \
		./mtd-read-test "$$mode" || exit; \
	done

mtd-read-test: mtd-read-test.c ../src/mtd.c include/libubox/md5.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -Iinclude -ffunction-sections \
		-fdata-sections -Wl,--gc-sections $(LDFLAGS) $< -o $@

clean:
	rm -f mtd-read-test
