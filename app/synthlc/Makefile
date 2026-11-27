# synthlc: synthetic latency-critical RESP server on Caladan.
ROOT_PATH=../../caladan
include $(ROOT_PATH)/build/shared.mk

librt_libs = $(ROOT_PATH)/bindings/cc/librt++.a
INC += -I$(ROOT_PATH)/bindings/cc
override CXXFLAGS += -Wno-subobject-linkage
RUNTIME_LIBS := $(RUNTIME_LIBS) -lnuma

all: synthlc

synthlc: synthlc.o $(librt_libs) $(RUNTIME_DEPS)
	$(LDXX) -o $@ $(LDFLAGS) synthlc.o $(librt_libs) $(RUNTIME_LIBS)

%.o: %.cc
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f synthlc synthlc.o
