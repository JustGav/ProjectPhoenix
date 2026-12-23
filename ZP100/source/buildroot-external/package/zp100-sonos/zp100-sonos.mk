################################################################################
#
# zp100-sonos
#
################################################################################

ZP100_SONOS_VERSION = 0.1.0
ZP100_SONOS_SITE = $(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-sonos/src
ZP100_SONOS_SITE_METHOD = local
ZP100_SONOS_LICENSE = MIT
ZP100_SONOS_DEPENDENCIES = zp100-cast

define ZP100_SONOS_BUILD_CMDS
	$(MAKE) -C $(@D) clean
	$(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D) \
		CFLAGS="$(TARGET_CFLAGS) -Wall -Wextra -Werror -Os" \
		LDFLAGS="$(TARGET_LDFLAGS)" \
		CAST_SRC=$(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-cast/src \
		zp100-sonos
endef

define ZP100_SONOS_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/zp100-sonos $(TARGET_DIR)/usr/bin/zp100-sonos
endef

$(eval $(generic-package))
