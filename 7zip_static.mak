.PHONY: sevenzip_static

sevenzip_static: $(O)/lib7z.a

$(O)/lib7z.a: $(OBJS)
	$(AR) rcs "$@" $(OBJS)
