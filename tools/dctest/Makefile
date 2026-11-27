# Direct calls checked against the game library (32-bit builds).
# usage: make && ./dctest libJadeEmpireCore.so patched.so && ./dclearn libJadeEmpireCore.so learned.so
all: dctest dclearn
dctest: dctest.c ../../loader/dc_insn.h
	gcc -m32 -O1 -Wall -o $@ dctest.c
dclearn: dclearn.c ../../loader/directcall.c ../../loader/dc_insn.h
	gcc -m32 -O1 -g -Wall -I../gtsim/include -I../../loader -o $@ dclearn.c ../../loader/directcall.c -lpthread
clean:
	rm -f dctest dclearn
