# Build:   make
# Install: sudo make install
CC       ?= gcc
CXX      ?= g++
CFLAGS   ?= -O2 -Wall
CXXFLAGS ?= -O2 -Wall
INSTALL  ?= install

VERSION  := 1.0.1
PKGS     := gtk+-3.0 libxfce4panel-2.0 libxfce4ui-2 libxfce4util-1.0 libxfconf-0
PKG_CFLAGS ?= $(shell pkg-config --cflags $(PKGS))
PKG_LIBS   ?= $(shell pkg-config --libs $(PKGS))

# The panel only looks for plugins in its own prefix.
LIBDIR   ?= $(shell pkg-config --variable=libdir libxfce4panel-2.0)
DATADIR  ?= $(shell pkg-config --variable=prefix libxfce4panel-2.0)/share
PLUGINS  := $(DESTDIR)$(LIBDIR)/xfce4/panel/plugins
DESKTOP  := $(DESTDIR)$(DATADIR)/xfce4/panel/plugins

DEFS     := -DGETTEXT_PACKAGE='"xfce4-cpugraph-plugin"' -DPACKAGE_LOCALE_DIR='"$(DATADIR)/locale"' \
            -DPACKAGE_NAME='"xfce4-cpugraph-plugin"' -DPACKAGE_VERSION='"1.2.10+tasks-$(VERSION)"' \
            -DHAVE_MALLOC_TRIM=1 -DG_LOG_DOMAIN='"xfce4-nvidia-graph"'
INCLUDES := -Icpugraph -Icpugraph/panel-plugin -Icpugraph/xfce4cpp

COMMON   := build/common/nvidia.o build/common/taskman.o
CPU      := $(patsubst %.cc,build/%.o,$(wildcard cpugraph/panel-plugin/*.cc cpugraph/xfce4cpp/*.cc)) \
            build/cpugraph/panel-plugin/plugin.o
GPU      := build/gpugraph/gpugraph.o

all: libgpugraph.so libcpugraph-tasks.so

libgpugraph.so: $(GPU) $(COMMON)
	$(CC) -shared -Wl,-z,defs $(LDFLAGS) -o $@ $^ $(PKG_LIBS) -ldl -lm

libcpugraph-tasks.so: $(CPU) $(COMMON)
	$(CXX) -shared -Wl,-z,defs $(LDFLAGS) -o $@ $^ $(PKG_LIBS) -ldl -lm

build/%.o: %.c
	@mkdir -p $(@D)
	$(CC) -std=gnu11 $(CFLAGS) -fPIC -MMD $(DEFS) $(INCLUDES) $(PKG_CFLAGS) -c $< -o $@

build/%.o: %.cc
	@mkdir -p $(@D)
	$(CXX) -std=c++17 $(CXXFLAGS) -fPIC -MMD $(DEFS) $(INCLUDES) $(PKG_CFLAGS) -c $< -o $@

-include $(shell find build -name '*.d' 2>/dev/null)

install: all
	$(INSTALL) -d $(PLUGINS) $(DESKTOP)
	$(INSTALL) -m 644 libgpugraph.so libcpugraph-tasks.so $(PLUGINS)
	$(INSTALL) -m 644 gpugraph/gpugraph.desktop cpugraph/cpugraph-tasks.desktop $(DESKTOP)

uninstall:
	rm -f $(PLUGINS)/libgpugraph.so $(PLUGINS)/libcpugraph-tasks.so
	rm -f $(DESKTOP)/gpugraph.desktop $(DESKTOP)/cpugraph-tasks.desktop

clean:
	rm -rf build libgpugraph.so libcpugraph-tasks.so

.PHONY: all install uninstall clean
