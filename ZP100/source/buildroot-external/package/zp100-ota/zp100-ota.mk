################################################################################
#
# zp100-ota
#
################################################################################

ZP100_OTA_VERSION = 0.1.0
ZP100_OTA_SITE = $(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-ota/src
ZP100_OTA_SITE_METHOD = local
ZP100_OTA_LICENSE = MIT

define ZP100_OTA_BUILD_CMDS
	$(MAKE) -C $(@D) clean
	$(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D) \
		CFLAGS="$(TARGET_CFLAGS) -Wall -Wextra -Werror -Os"
endef

define ZP100_OTA_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/zp100-ota $(TARGET_DIR)/usr/sbin/zp100-ota
endef

$(eval $(generic-package))
