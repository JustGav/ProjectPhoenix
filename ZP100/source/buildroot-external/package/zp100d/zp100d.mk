################################################################################
#
# zp100d
#
################################################################################

ZP100D_VERSION = 0.1.0
ZP100D_SITE = $(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100d/src
ZP100D_SITE_METHOD = local
ZP100D_LICENSE = MIT

define ZP100D_BUILD_CMDS
	$(MAKE) -C $(@D) clean
	$(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D) \
		CFLAGS="$(TARGET_CFLAGS) -Wall -Wextra -Werror -Os"
endef

define ZP100D_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/zp100d $(TARGET_DIR)/usr/sbin/zp100d
endef

$(eval $(generic-package))
