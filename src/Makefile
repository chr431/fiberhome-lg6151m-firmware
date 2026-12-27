# Host-side build & link verification for all 8 shipped V6 C daemons.
# Replaces compile-only checks with real linking under -DLG_SINK_V6 -Werror.
# Usage:
#   make -C src
#   make -C src HARDEN=1
#   make -C src SANITIZE=1
#   make -C src OUT=/tmp/lg-out

CC       ?= cc
OUT      ?= ../out/host-daemons
HARDEN   ?= 1
SANITIZE ?= 0

BASE_CFLAGS := -std=c11 -O2 -ffunction-sections -fdata-sections \
	-Wall -Wextra -Werror -Wformat=2 -Wformat-security -Wstrict-prototypes -Wundef \
	-DLG_SINK_V6
BASE_LDFLAGS := -Wl,--gc-sections

ifeq ($(HARDEN),1)
BASE_CFLAGS  += -fPIE -fstack-protector-strong -D_FORTIFY_SOURCE=2
BASE_LDFLAGS += -pie -Wl,-z,relro,-z,now
endif

ifeq ($(SANITIZE),1)
BASE_CFLAGS  += -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
BASE_LDFLAGS += -fsanitize=address,undefined
endif

INC_HW := -Icommon -Ilg6151m-fan -Ilg6151m-hwmon -Ilg6151m-keyd -Ilg6151m-pmic
INC_MD := -Icommon -Ilibmipc -Ilg6151m-modemd -Ilg6151m-mdboot -Ilg6151m-rpcd -Ilg6151m-mdfs

HW_COMMON := common/lg_util.c common/lg_json.c common/lg_sink_v6.c

DAEMONS := \
	$(OUT)/lg6151m-fan \
	$(OUT)/lg6151m-hwmon \
	$(OUT)/lg6151m-keyd \
	$(OUT)/lg6151m-modemd \
	$(OUT)/lg6151m-modem-nvram \
	$(OUT)/lg6151m-mdboot \
	$(OUT)/lg6151m-rpcd \
	$(OUT)/lg6151m-mdfs \
	$(OUT)/lg6151m-wanprobed \
	$(OUT)/lg6151m-speedtestd

.PHONY: all clean
all: $(DAEMONS)

$(OUT):
	mkdir -p $(OUT)

$(OUT)/lg6151m-fan: $(HW_COMMON) lg6151m-fan/fan_core.c lg6151m-fan/lg6151m-fan.c | $(OUT)
	$(CC) $(BASE_CFLAGS) $(INC_HW) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-hwmon: $(HW_COMMON) lg6151m-hwmon/hwmon_core.c lg6151m-hwmon/lg6151m-hwmon.c | $(OUT)
	$(CC) $(BASE_CFLAGS) $(INC_HW) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-keyd: $(HW_COMMON) lg6151m-keyd/key_core.c lg6151m-keyd/lg6151m-keyd.c | $(OUT)
	$(CC) $(BASE_CFLAGS) $(INC_HW) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-modemd: \
	common/lg_sink_v6.c common/lg_util.c common/lg_json.c \
	libmipc/mipc_ccci.c libmipc/mipc_chan.c libmipc/mipc_datacall.c libmipc/mipc_frame.c libmipc/mipc_port.c \
	lg6151m-modemd/lg6151m-modemd.c lg6151m-modemd/modemd_doc_cli.c lg6151m-modemd/modemd_sms.c lg6151m-modemd/modemd_query.c lg6151m-modemd/modem_fsm.c lg6151m-modemd/modemdoc.c \
	lg6151m-modemd/netagent.c lg6151m-modemd/netagent_run.c lg6151m-modemd/mdsvc.c lg6151m-modemd/sms.c lg6151m-modemd/sms_pdu.c | $(OUT)
	$(CC) $(BASE_CFLAGS) $(INC_MD) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-modem-nvram: lg6151m-modemd/nvram_ready.c lg6151m-modemd/nvram_ready_main.c | $(OUT)
	$(CC) $(BASE_CFLAGS) $(INC_MD) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-mdboot: lg6151m-mdboot/mdboot.c lg6151m-mdboot/ccb.c lg6151m-mdboot/monitor.c lg6151m-mdboot/lg6151m-mdboot.c | $(OUT)
	$(CC) $(BASE_CFLAGS) $(INC_MD) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-rpcd: common/lg_ccci.c common/port_write.c lg6151m-rpcd/rpc_msg.c lg6151m-rpcd/drdi.c lg6151m-rpcd/lg6151m-rpcd.c | $(OUT)
	$(CC) $(BASE_CFLAGS) -pthread $(INC_MD) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-mdfs: common/lg_ccci.c lg6151m-mdfs/fs_msg.c lg6151m-mdfs/fs_serve.c lg6151m-mdfs/fs_serve_dir.c lg6151m-mdfs/fs_serve_find.c lg6151m-mdfs/fs_binregion.c common/port_write.c lg6151m-mdfs/lg6151m-mdfs.c | $(OUT)
	$(CC) $(BASE_CFLAGS) -pthread $(INC_MD) $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-wanprobed: lg6151m-wanprobe/wanprobe_core.c lg6151m-wanprobe/lg6151m-wanprobed.c | $(OUT)
	$(CC) $(BASE_CFLAGS) -Ilg6151m-wanprobe $(BASE_LDFLAGS) -o $@ $^

$(OUT)/lg6151m-speedtestd: lg6151m-speedtestd/speedtest_core.c lg6151m-speedtestd/lg6151m-speedtestd.c | $(OUT)
	$(CC) $(BASE_CFLAGS) -pthread -Ilg6151m-speedtestd $(BASE_LDFLAGS) -o $@ $^ -lssl -lcrypto

clean:
	rm -rf $(OUT)
