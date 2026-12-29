# 便携核心单元测试（gcc；与 CI ubuntu-tests 同一命令：make -C tests）。
# 本仓不做删除动作——不提供 clean 目标；测试临时文件用 PID 后缀命名避免叠加。

CC      ?= gcc
# _POSIX_C_SOURCE：localtime_r 在严格 -std=c11 下默认不暴露（glibc 特性宏）。
CFLAGS  := -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -I../common

BINS    := test_match test_parse test_log test_proto test_traffic test_nettarget

all: $(BINS)
	./test_match
	./test_parse
	./test_log
	./test_proto
	./test_traffic
	./test_nettarget

test_match: test_match.c ../common/RsRules.c ../common/RsRules.h ../common/RsProto.h
	$(CC) $(CFLAGS) test_match.c ../common/RsRules.c -o $@

test_parse: test_parse.c ../common/RsRules.c ../common/RsRules.h ../common/RsProto.h
	$(CC) $(CFLAGS) test_parse.c ../common/RsRules.c -o $@

test_log: test_log.c ../common/RsLog.c ../common/RsLog.h
	$(CC) $(CFLAGS) test_log.c ../common/RsLog.c -o $@

test_proto: test_proto.c ../common/RsProto.h
	$(CC) $(CFLAGS) test_proto.c -o $@

test_traffic: test_traffic.c ../common/RsTraffic.c ../common/RsTraffic.h ../common/RsProto.h
	$(CC) $(CFLAGS) test_traffic.c ../common/RsTraffic.c -o $@

test_nettarget: test_nettarget.c ../common/RsRules.c ../common/RsRules.h ../common/RsProto.h
	$(CC) $(CFLAGS) test_nettarget.c ../common/RsRules.c -o $@
