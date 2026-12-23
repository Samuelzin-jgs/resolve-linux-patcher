# VapourSynth OpenFX effect.  OFX_DIR holds OpenFX-1.4/include and Support/
# (Resolve ships both in /opt/resolve/Developer/OpenFX).
OFX_DIR ?= /opt/resolve/Developer/OpenFX
BUNDLE = build/rlp_vapoursynth.ofx.bundle
CXXFLAGS = -O2 -std=gnu++17 -fPIC -fvisibility=hidden -Wall \
	-I$(OFX_DIR)/OpenFX-1.4/include -I$(OFX_DIR)/Support/include $(EXTRA_CXXFLAGS)
SUPPORT = ofxsCore ofxsImageEffect ofxsInteract ofxsLog ofxsMultiThread ofxsParams \
	ofxsProperty ofxsPropertyValidation
OBJS = build/VSFilter.o $(SUPPORT:%=build/%.o)

$(BUNDLE)/Contents/Linux-x86-64/rlp_vapoursynth.ofx: $(OBJS) rlp_vs_server.py
	mkdir -p $(BUNDLE)/Contents/Linux-x86-64 $(BUNDLE)/Contents/Resources
	$(CXX) -shared -fvisibility=hidden -static-libstdc++ -static-libgcc $(OBJS) -o $@
	cp rlp_vs_server.py $(BUNDLE)/Contents/Resources/

build/VSFilter.o: VSFilter.cpp
	@mkdir -p build
	$(CXX) -c $< -o $@ $(CXXFLAGS)

build/%.o: $(OFX_DIR)/Support/Library/%.cpp
	@mkdir -p build
	$(CXX) -c $< -o $@ $(CXXFLAGS) -w

clean:
	rm -rf build
