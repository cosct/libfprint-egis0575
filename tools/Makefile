# 研究仓库评测小工具。依赖仓库内 libfprint/ 子树（相对本目录为
# ../libfprint/，见 README 构建步骤）：
#   make                # egis0575-matcher-test（C matcher 交叉验证）
#                       # + egis0575-feedback-eval（验证回馈 FAR 离线复核）
#                       # + egis0575-replay（离线样本回放）
#   make eval_bz3       # 离线 Bozorth3 评测（先构建 libfprint 得到 NBIS 静态库：
#                       #   meson setup ../libfprint/builddir ../libfprint && \
#                       #   meson compile -C ../libfprint/builddir）
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
DRV     := ../libfprint/libfprint/drivers/egis0575
NBISINC := ../libfprint/libfprint/nbis/include \
           ../libfprint/libfprint/nbis/libfprint-include \
           ../libfprint/libfprint
BUILD   ?= ../libfprint/builddir
FPLIB   := $(abspath $(BUILD))/libfprint
NBISLIB := $(FPLIB)/libnbis.a
GLIBCF  := $(shell pkg-config --cflags glib-2.0)
GLIBLD  := $(shell pkg-config --libs glib-2.0)

.PHONY: all clean check

REPLAY_SRCS := $(DRV)/egis0575-engine.c \
               $(DRV)/egis0575-matcher.c \
               $(DRV)/egis0575-template.c \
               $(DRV)/egis0575-profile.c \
               $(DRV)/egis0575-quality.c \
               $(DRV)/egis0575-preprocess.c \
               $(DRV)/egis0575-preprocess-corners.c \
               $(DRV)/egis0575-preprocess-repair.c \
               $(DRV)/egis0575-preprocess-quality.c \
               $(DRV)/egis0575-preprocess-profile.c \
               $(DRV)/egis0575-preprocess-select.c

all: egis0575-matcher-test egis0575-feedback-eval egis0575-replay

# Synthetic-only: the evaluators refuse --self-test with real print/session paths.
check: egis0575-feedback-eval egis0575-replay
	./egis0575-feedback-eval --self-test
	./egis0575-replay --self-test
	python3 ./egis0575-acceptance.py --self-test
	python3 -I -B ./eh575-calibration-evidence.py

egis0575-matcher-test: egis0575-matcher-test.c \
                       $(DRV)/egis0575-matcher.c $(DRV)/egis0575-matcher.h
	$(CC) $(CFLAGS) -I$(DRV) -o $@ egis0575-matcher-test.c \
	      $(DRV)/egis0575-matcher.c -lm

egis0575-feedback-eval: egis0575-feedback-eval.c \
                        $(DRV)/egis0575-matcher.c $(DRV)/egis0575-matcher.h
	$(CC) $(CFLAGS) -I$(DRV) $(GLIBCF) -o $@ egis0575-feedback-eval.c \
	      $(DRV)/egis0575-matcher.c $(GLIBLD) -lm

egis0575-replay: egis0575-replay.c $(REPLAY_SRCS) \
                 $(DRV)/egis0575-engine.h $(DRV)/egis0575-quality.h \
                 $(DRV)/egis0575-engine-format.h $(DRV)/egis0575-profile.h \
                 $(DRV)/egis0575-matcher.h $(DRV)/egis0575-template.h $(DRV)/egis0575.h \
                 $(DRV)/egis0575-preprocess.h $(DRV)/egis0575-preprocess-internal.h
	$(CC) $(CFLAGS) -I$(DRV) -I$(DRV)/../.. $(GLIBCF) -o $@ egis0575-replay.c \
	      $(REPLAY_SRCS) $(GLIBLD) -lm

# Optional v7 replay with the build tree's real NBIS gate and pixman resize.
# Relink on each request: changing BUILD can select older archives and a
# different runtime library path without changing any source timestamps.
.PHONY: egis0575-replay-nbis
egis0575-replay-nbis: egis0575-replay.c $(FPLIB)/libfprint-drivers.a \
                      $(FPLIB)/libfprint-private.a $(NBISLIB) $(FPLIB)/libfprint-2.so
	$(CC) $(CFLAGS) -DEGIS0575_REPLAY_NBIS -I$(DRV) -I$(FPLIB) -I$(BUILD) \
	      $(addprefix -I,$(NBISINC)) $(shell pkg-config --cflags gio-unix-2.0 gusb pixman-1) \
	      -o $@ $^ -Wl,-rpath,$(FPLIB) $(shell pkg-config --libs gio-unix-2.0 gusb pixman-1) -lm

$(NBISLIB):
	@test -f "$@" || { echo "缺少 $@——先构建 libfprint（见文件头注释）" >&2; exit 1; }

eval_bz3: eval_bz3.c $(NBISLIB)
	$(CC) $(CFLAGS) $(addprefix -I,$(NBISINC)) $(GLIBCF) -o $@ eval_bz3.c \
	      $(NBISLIB) $(GLIBLD) -lm

clean:
	rm -f egis0575-matcher-test egis0575-feedback-eval egis0575-replay egis0575-replay-nbis eval_bz3
