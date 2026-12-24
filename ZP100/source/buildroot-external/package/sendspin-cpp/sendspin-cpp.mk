################################################################################
#
# sendspin-cpp
#
# Source: https://github.com/Sendspin/sendspin-cpp (v0.10.0)
#
################################################################################

SENDSPIN_CPP_VERSION = v0.10.0
SENDSPIN_CPP_SITE = https://github.com/Sendspin/sendspin-cpp.git
SENDSPIN_CPP_SITE_METHOD = git
SENDSPIN_CPP_LICENSE = Apache-2.0
SENDSPIN_CPP_LICENSE_FILES = LICENSE

# Note: sendspin-cpp's host.cmake uses CMake FetchContent for ArduinoJson v7.4.3,
# IXWebSocket v13.0.0, micro-flac v0.3.1, micro-opus v0.3.5, and esphome-libs/noise-c.
# For offline/reproducible Buildroot builds, mirror those tarballs into BR2_DL_DIR
# and pass -DFETCHCONTENT_SOURCE_DIR_<NAME>=... (or vendor as git submodules).
SENDSPIN_CPP_CONF_OPTS = \
	-DCMAKE_BUILD_TYPE=MinSizeRel \
	-DBUILD_EXAMPLES=OFF \
	-DSENDSPIN_ENABLE_PLAYER=ON \
	-DSENDSPIN_ENABLE_METADATA=OFF \
	-DSENDSPIN_ENABLE_CONTROLLER=OFF \
	-DSENDSPIN_ENABLE_SOURCE=ON \
	-DSENDSPIN_ENABLE_COLOR=OFF \
	-DSENDSPIN_ENABLE_ARTWORK=OFF \
	-DSENDSPIN_ENABLE_VISUALIZER=OFF \
	-DUSE_TLS=OFF \
	-DUSE_ZLIB=OFF \
	-DBUILD_SHARED_LIBS=OFF

ifeq ($(BR2_PACKAGE_SENDSPIN_CPP_OPUS),y)
SENDSPIN_CPP_CONF_OPTS += -DSENDSPIN_ENABLE_OPUS=ON
else
SENDSPIN_CPP_CONF_OPTS += -DSENDSPIN_ENABLE_OPUS=OFF
endif

ifeq ($(BR2_PACKAGE_SENDSPIN_CPP_ALSA),y)
SENDSPIN_CPP_DEPENDENCIES += alsa-lib
SENDSPIN_CPP_CONF_OPTS += -DSENDSPIN_CLI_WITH_ALSA=ON
else
SENDSPIN_CPP_CONF_OPTS += -DSENDSPIN_CLI_WITH_ALSA=OFF
endif

ifeq ($(BR2_PACKAGE_AVAHI_LIBDNSSD_COMPATIBILITY),y)
SENDSPIN_CPP_DEPENDENCIES += avahi
SENDSPIN_CPP_CONF_OPTS += -DSENDSPIN_CLI_WITH_MDNS=ON
else
SENDSPIN_CPP_CONF_OPTS += -DSENDSPIN_CLI_WITH_MDNS=OFF
endif

define SENDSPIN_CPP_INSTALL_ZP100_PLAYER
	$(TARGET_CXX) $(TARGET_CXXFLAGS) -Os -std=c++20 \
		-DSENDSPIN_ENABLE_PLAYER \
		-DSENDSPIN_ENABLE_SOURCE \
		-I$($(PKG)_BUILDDIR)/include \
		-I$($(PKG)_SRCDIR)/include \
		-o $($(PKG)_BUILDDIR)/zp100-sendspin \
		$($(PKG)_PKGDIR)/src/zp100-sendspin.cpp \
		$$(find $($(PKG)_BUILDDIR) -name libsendspin.a | head -n 1) \
		$$(find $($(PKG)_BUILDDIR) -name libixwebsocket.a | head -n 1) \
		$$(find $($(PKG)_BUILDDIR) -name libmicro_flac.a | head -n 1) \
		$$(find $($(PKG)_BUILDDIR) -name libmicro_ogg_demuxer.a | head -n 1) \
		$$(find $($(PKG)_BUILDDIR) -name libnoise_c.a | head -n 1) \
		$(TARGET_LDFLAGS) -latomic -lpthread
	$(INSTALL) -D -m 0755 $($(PKG)_BUILDDIR)/zp100-sendspin \
		$(TARGET_DIR)/usr/bin/zp100-sendspin
endef
SENDSPIN_CPP_POST_INSTALL_TARGET_HOOKS += SENDSPIN_CPP_INSTALL_ZP100_PLAYER

$(eval $(cmake-package))
