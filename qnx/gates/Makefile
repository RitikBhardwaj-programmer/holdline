# Gate programs (Stage 1). Build from Git Bash with the SDP's make:
#   source ~/qnx800/qnxsdp-env.sh && make -C qnx/gates
CC      = qcc -Vgcc_ntox86_64
CFLAGS  = -std=gnu17 -O2 -Wall -Wextra -Werror
OUT     = ../../build/qnx/gates

all: $(OUT)/hello_rm $(OUT)/g2_tick $(OUT)/g2_burn $(OUT)/g3_restart_time $(OUT)/g1_policy.bin

$(OUT):
	mkdir -p $(OUT)

$(OUT)/hello_rm: hello_rm.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lsecpol

$(OUT)/g2_tick: g2_tick.c ../common/jitter.c ../common/jitter.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ g2_tick.c ../common/jitter.c

$(OUT)/g2_burn: g2_burn.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/g3_restart_time: g3_restart_time.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/g1_policy.bin: g1_policy.txt | $(OUT)
	secpolcompile -o $@ $<

clean:
	rm -rf $(OUT)

.PHONY: all clean
