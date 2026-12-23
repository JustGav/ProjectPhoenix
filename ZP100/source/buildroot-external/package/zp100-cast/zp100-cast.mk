################################################################################
#
# zp100-cast
#
################################################################################

ZP100_CAST_VERSION = 0.1.0
ZP100_CAST_SITE = $(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-cast/src
ZP100_CAST_SITE_METHOD = local
ZP100_CAST_LICENSE = MIT
ZP100_CAST_DEPENDENCIES = mbedtls

define ZP100_CAST_BUILD_CMDS
	$(MAKE) -C $(@D) clean
	$(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D) \
		CFLAGS="$(TARGET_CFLAGS) -Wall -Wextra -Werror -Os" \
		LDFLAGS="$(TARGET_LDFLAGS) -lmbedtls -lmbedx509 -lmbedcrypto" \
		zp100-priority zp100-cast pp-fetch
endef

define ZP100_CAST_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/zp100-cast $(TARGET_DIR)/usr/bin/zp100-cast
	$(INSTALL) -D -m 0755 $(@D)/zp100-priority $(TARGET_DIR)/usr/bin/zp100-priority
	$(INSTALL) -D -m 0755 $(@D)/pp-fetch $(TARGET_DIR)/usr/sbin/pp-fetch
endef

$(eval $(generic-package))
