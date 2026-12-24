# qbae level editor subproject: editor GUI + in-tree q3map2/mbspc tools.
# Third-party sources live under tools/ (NetRadiant-custom, GPL-2.0) and
# third_party/imgui (MIT); see tools/LICENSE-GPL-2.0.txt and
# third_party/imgui/LICENSE.txt. Assimp support in q3map2 is stubbed out
# (Q3E_NO_ASSIMP in tools/q3map2/model.cpp); native Q3 model loaders remain.

CXX ?= g++
CC ?= gcc

SDL_CFLAGS := $(shell pkg-config --cflags sdl2)
SDL_LIBS := $(shell pkg-config --libs sdl2)

IMGUI_SRCS := \
	third_party/imgui/imgui.cpp \
	third_party/imgui/imgui_draw.cpp \
	third_party/imgui/imgui_tables.cpp \
	third_party/imgui/imgui_widgets.cpp \
	third_party/imgui/backends/imgui_impl_sdl2.cpp \
	third_party/imgui/backends/imgui_impl_opengl3.cpp

EDITOR_SRCS := src/main.cpp src/mapdoc.cpp src/project.cpp

Q3MAP2_SRCS := \
	$(wildcard tools/q3map2/*.cpp) \
	$(wildcard tools/common/*.cpp) \
	$(shell find tools/libs/mathlib tools/libs/crnlib tools/libs/webplib tools/libs/l_net -name '*.cpp' -o -name '*.c' 2>/dev/null) \
	$(shell find tools/libs/picomodel -name '*.cpp' -o -name '*.c' 2>/dev/null) \
	tools/libs/etclib.c tools/libs/filematch.c tools/libs/ddslib.c

Q3MAP2_DEFS := -DPOSIX -DXWINDOWS -DQ3E_NO_ASSIMP \
	-DRADIANT_VERSION='"1.6.0n"' -DRADIANT_MAJOR_VERSION='"1"' -DRADIANT_MINOR_VERSION='"6"' \
	-DRADIANT_ABOUTMSG='"Custom build"' -DQ3MAP_VERSION='"2.5.17n"' -DRADIANT_EXECUTABLE='"x86_64"'
Q3MAP2_INCLUDES := -Itools/common -Itools/libs -Itools/include -Itools/q3map2 \
	$(shell pkg-config --cflags glib-2.0 libxml-2.0 libpng 2>/dev/null)
Q3MAP2_LIBS := $(shell pkg-config --libs glib-2.0 libxml-2.0 libpng 2>/dev/null) -ljpeg -lz -lm -lpthread

EDITOR_OBJS := $(EDITOR_SRCS:%.cpp=build/%.o) $(IMGUI_SRCS:%.cpp=build/%.o)
Q3MAP2_OBJS := $(Q3MAP2_SRCS:%.cpp=build/%.o)
Q3MAP2_OBJS := $(Q3MAP2_OBJS:%.c=build/%.o)

all: bin/leveleditor bin/q3map2 bin/mbspc

bin/leveleditor: $(EDITOR_OBJS)
	@mkdir -p bin
	$(CXX) $^ -o $@ $(SDL_LIBS) -lGL -ldl -lm

bin/q3map2: $(Q3MAP2_OBJS)
	@mkdir -p bin
	$(CXX) $^ -o $@ $(Q3MAP2_LIBS)

bin/mbspc:
	@mkdir -p tools/mbspc/build/linux/obj
	cd tools/mbspc && $(MAKE) -j8
	@mkdir -p bin
	cp tools/mbspc/build/linux/mbspc $@

build/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++17 -O2 -Wall -Ithird_party/imgui -Ithird_party/imgui/backends -Isrc $(SDL_CFLAGS) -c $< -o $@

build/tools/q3map2/%.o: tools/q3map2/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O2 -Wno-unused-parameter -Wno-cast-qual -fno-strict-aliasing $(Q3MAP2_DEFS) $(Q3MAP2_INCLUDES) -c $< -o $@

build/tools/common/%.o: tools/common/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O2 -Wno-unused-parameter -Wno-cast-qual -fno-strict-aliasing $(Q3MAP2_DEFS) $(Q3MAP2_INCLUDES) -c $< -o $@

build/tools/libs/%.o: tools/libs/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++20 -O2 -Wno-unused-parameter -Wno-cast-qual -fno-strict-aliasing $(Q3MAP2_DEFS) $(Q3MAP2_INCLUDES) -c $< -o $@

build/tools/libs/%.o: tools/libs/%.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O2 -Wno-unused-parameter -fno-strict-aliasing $(Q3MAP2_DEFS) $(Q3MAP2_INCLUDES) -c $< -o $@

.PHONY: all clean
clean:
	rm -rf bin build
	$(MAKE) -C tools/mbspc clean 2>/dev/null || true
