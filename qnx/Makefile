# Target processes (Stages 3 and 4). Build from Git Bash with the SDP's make:
#   source ~/qnx800/qnxsdp-env.sh && make -C qnx
# CHAOS=0 builds without the chaos hooks: no chaos binary, and ai_advisor, sensor_mgr and the
# gateway have no burn / ramp / chaos code (devctl answers ENOSYS). A separate output folder
# keeps both builds apart: make -C qnx CHAOS=0 OUT=../build/qnx/nochaos
CC      = qcc -Vgcc_ntox86_64
CFLAGS  = -std=gnu17 -O2 -Wall -Wextra -Werror
OUT     = ../build/qnx/stage3
COMMON  = common/state.c common/clamp.c common/druglib.c common/jitter.c
HDRS    = hl_qnx.h hl_rm.h common/proto.h common/state.h common/jitter.h
CHAOS  ?= 1

ALL = $(OUT)/sensor_mgr $(OUT)/pump_mgr $(OUT)/control_loop $(OUT)/hl_ctl $(OUT)/s3_probe $(OUT)/s4_probe $(OUT)/h2_probe \
      $(OUT)/ai_advisor $(OUT)/gateway $(OUT)/g3_restart_time
ifeq ($(CHAOS),1)
ALL += $(OUT)/chaos
CHAOSFLAG = -DHOLDLINE_CHAOS
endif

all: $(ALL)

$(OUT):
	mkdir -p $(OUT)

$(OUT)/sensor_mgr: sensor_mgr/sensor_mgr.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) $(CHAOSFLAG) -o $@ $< -lsecpol -lplms

$(OUT)/pump_mgr: pump_mgr/pump_mgr.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lsecpol -lplms

$(OUT)/control_loop: control_loop/control_loop.c $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ control_loop/control_loop.c $(COMMON)

$(OUT)/hl_ctl: control_loop/hl_ctl.c $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ control_loop/hl_ctl.c $(COMMON)

$(OUT)/s3_probe: probes/s3_probe.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/s4_probe: probes/s4_probe.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/h2_probe: probes/h2_probe.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/ai_advisor: ai_advisor/ai_advisor.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) $(CHAOSFLAG) -o $@ $< -lsecpol -lplms

$(OUT)/gateway: gateway/gateway.c common/json.c common/json.h $(COMMON) $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) $(CHAOSFLAG) -o $@ gateway/gateway.c common/json.c $(COMMON) -lsocket

$(OUT)/g3_restart_time: gates/g3_restart_time.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT)/chaos: chaos/chaos.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -DHOLDLINE_CHAOS -o $@ $< -lsecpol -lplms

clean:
	rm -rf $(OUT)

.PHONY: all clean
