################################################################################
#
# zp100-airplay
#
################################################################################

ZP100_AIRPLAY_VERSION = 0.1.0
ZP100_AIRPLAY_SITE = $(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-airplay/src
ZP100_AIRPLAY_SITE_METHOD = local
ZP100_AIRPLAY_LICENSE = MIT
ZP100_AIRPLAY_DEPENDENCIES = mbedtls zp100-cast

define ZP100_AIRPLAY_BUILD_CMDS
	$(MAKE) -C $(@D) clean
	$(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D) \
		CFLAGS="$(TARGET_CFLAGS) -Wall -Wextra -Werror -Os" \
		LDFLAGS="$(TARGET_LDFLAGS) -lmbedtls -lmbedx509 -lmbedcrypto" \
		CAST_SRC=$(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-cast/src \
		zp100-airplay
endef

define ZP100_AIRPLAY_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/zp100-airplay $(TARGET_DIR)/usr/bin/zp100-airplay
endef

$(eval $(generic-package))
