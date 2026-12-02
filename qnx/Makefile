# Stage 3 processes. Build from Git Bash with the SDP's make:
#   source ~/qnx800/qnxsdp-env.sh && make -C qnx
CC      = qcc -Vgcc_ntox86_64
CFLAGS  = -std=gnu17 -O2 -Wall -Wextra -Werror
OUT     = ../build/qnx/stage3
COMMON  = common/state.c common/clamp.c common/druglib.c common/jitter.c
HDRS    = hl_qnx.h common/proto.h common/state.h common/jitter.h

all: $(OUT)/sensor_mgr $(OUT)/pump_mgr $(OUT)/control_loop $(OUT)/hl_ctl $(OUT)/s3_probe

$(OUT):
	mkdir -p $(OUT)

$(OUT)/sensor_mgr: sensor_mgr/sensor_mgr.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/pump_mgr: pump_mgr/pump_mgr.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/control_loop: control_loop/control_loop.c $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ control_loop/control_loop.c $(COMMON)

$(OUT)/hl_ctl: control_loop/hl_ctl.c $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ control_loop/hl_ctl.c $(COMMON)

$(OUT)/s3_probe: probes/s3_probe.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -rf $(OUT)

.PHONY: all clean
