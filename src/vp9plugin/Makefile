# WebM (VP9 + Opus) export plugin for DaVinci Resolve Studio.
#   make FFMPEG_INC=<ffmpeg 6.0 include dir> FFMPEG_LIB=<dir with libavformat.so.60 ...>
#   make ... VPX_LIBS=/p/libvpx.a OPUS_LIBS=/p/libopus.a   (static, for release builds)
# libavformat/libavcodec/libavutil are the ones resolve-linux-patcher installs into
# /opt/resolve/libs; Resolve has them loaded already when it loads the plugin.
CXX ?= g++
CXXFLAGS ?= -O2
EXTRA_CXXFLAGS ?=
FFMPEG_INC ?= /usr/include
FFMPEG_LIB ?= /opt/resolve/libs
VPX_LIBS ?= $(shell pkg-config --libs vpx)
OPUS_LIBS ?= $(shell pkg-config --libs opus)
CXXFLAGS += -std=c++17 -fPIC -fvisibility=hidden -Wall -Wno-unused-variable -Wno-multichar \
            -Isdk/include -I$(FFMPEG_INC) $(EXTRA_CXXFLAGS) $(shell pkg-config --cflags vpx opus 2>/dev/null)
LDFLAGS += -shared -static-libstdc++ -static-libgcc -Wl,--no-undefined -Wl,--as-needed \
           -L$(FFMPEG_LIB) -Wl,-rpath,/opt/resolve/libs

NAME = rlp_webm_plugin
OUT = build/$(NAME).dvcp.bundle/Contents/Linux-x86-64/$(NAME).dvcp
SRCS = plugin.cpp vp9_encoder.cpp opus_encoder.cpp webm_container.cpp \
       sdk/wrapper/host_api.cpp sdk/wrapper/plugin_api.cpp

all: $(OUT)

$(OUT): $(SRCS) $(wildcard *.h)
	mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(SRCS) $(LDFLAGS) $(VPX_LIBS) $(OPUS_LIBS) \
	    -l:libavformat.so.60 -l:libavcodec.so.60 -l:libavutil.so.58 -lpthread -lm -o $@

clean:
	rm -rf build

.PHONY: all clean
