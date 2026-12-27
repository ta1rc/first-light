CXX = clang++
FLAGS = -std=c++20 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror
.DEFAULT_GOAL = all

# Verilator and QEMU cannot build in a folder with spaces in its path, so their work happens in a cache folder.
CACHE ?= $(HOME)/Library/Caches/first-light
RTL = camera.v colour.v pack.v writer.v fifo.v gamma.v

# The chip is built twice. The first build watches itself run for three seconds, and the compiler uses what it saw to lay out
# the second one. That saves a sixth of the time, and the camera has to keep up with 30 pictures a second.
VERILATE = verilator --cc --build -j 2 -Wall -O3 --x-assign fast --x-initial fast --noassert --top-module camera --no-timing
CHIPFLAGS = -std=c++20 -O3 -mcpu=native -fPIC -fvisibility=hidden
build/libcamchip.a: $(RTL:%=chip/rtl/%) $(wildcard chip/model/*) chip/test/bench.cpp
	@mkdir -p build $(CACHE)/chip && cp chip/rtl/*.v chip/model/camchip.* chip/test/bench.cpp $(CACHE)/chip/
	cd $(CACHE)/chip && rm -rf first lib && $(VERILATE) --exe -CFLAGS "$(CHIPFLAGS) -fprofile-instr-generate" -LDFLAGS -fprofile-instr-generate \
	  --Mdir first $(RTL) camchip.cpp bench.cpp >first.log 2>&1 || (cat first.log; false)
	cd $(CACHE)/chip && LLVM_PROFILE_FILE=run.raw first/Vcamera bench.world && xcrun llvm-profdata merge run.raw -o run.profile
	cd $(CACHE)/chip && $(VERILATE) -CFLAGS "$(CHIPFLAGS) -fprofile-instr-use=$(CACHE)/chip/run.profile" \
	  --Mdir lib $(RTL) camchip.cpp >lib.log 2>&1 || (cat lib.log; false)
	cd $(CACHE)/chip/lib && rm -f libcamchip.a && ar rcs libcamchip.a *.o && ranlib libcamchip.a
	cp $(CACHE)/chip/lib/libcamchip.a build/
build/libcamchip.dylib: build/libcamchip.a
	$(CXX) -shared -Wl,-force_load,$< -o $@

# The media engine. `checked` builds stop at the first memory error or undefined behaviour.
CHECKS = -g -fsanitize=address,undefined -fno-sanitize-recover=all
PARTS = $(wildcard media/*.hpp)
build/camera: media/camera.cpp media/h264.cpp media/source_chip.cpp build/libcamchip.a $(PARTS)
	$(CXX) $(FLAGS) -O3 -Imedia $(filter %.cpp %.a,$^) -o $@
build/viewer: media/viewer.cpp $(PARTS)
	$(CXX) $(FLAGS) -Imedia $< -o $@

build/scene: scene/scene.cpp chip/model/camchip.h
	@mkdir -p build
	$(CXX) $(FLAGS) -O3 -ffast-math $< -o $@

build/%-checked: tests/%.cpp media/h264.cpp $(PARTS)
	@mkdir -p build
	$(CXX) $(FLAGS) $(CHECKS) -Imedia $(filter %.cpp,$^) -o $@
build/%-plain: tests/%.cpp media/h264.cpp $(PARTS)
	@mkdir -p build
	$(CXX) $(FLAGS) -O3 -DFL_PLAIN -Imedia $(filter %.cpp,$^) -o $@
build/%: tests/%.cpp media/h264.cpp $(PARTS)
	@mkdir -p build
	$(CXX) $(FLAGS) -O3 -Imedia $(filter %.cpp,$^) -o $@

all: build/libcamchip.dylib build/camera build/viewer build/scene

tests: all build/call build/encode build/encode-checked build/encode-plain build/units-checked build/fuzz-checked

.PHONY: all tests clean
clean:
	rm -rf build
