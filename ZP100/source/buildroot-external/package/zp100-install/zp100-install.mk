################################################################################
#
# zp100-install
#
################################################################################

ZP100_INSTALL_VERSION = 0.1.0
ZP100_INSTALL_SITE = $(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-install/src
ZP100_INSTALL_SITE_METHOD = local
ZP100_INSTALL_LICENSE = MIT

define ZP100_INSTALL_BUILD_CMDS
	$(MAKE) -C $(@D) clean
	$(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D) \
		CFLAGS="$(TARGET_CFLAGS) -Wall -Wextra -Werror -Os" \
		LDFLAGS="$(TARGET_LDFLAGS) -static" \
		STAGE0_INCLUDE="$(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/../../firmware/zp100-stage0/include"
endef

define ZP100_INSTALL_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/zp100-install $(TARGET_DIR)/usr/sbin/zp100-install
endef

$(eval $(generic-package))
