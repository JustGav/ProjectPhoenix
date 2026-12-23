################################################################################
#
# zp100-dsp
#
################################################################################

ZP100_DSP_VERSION = 0.1.0
ZP100_DSP_SITE = $(BR2_EXTERNAL_SONOS_SENDSPIN_PATH)/package/zp100-dsp/src
ZP100_DSP_SITE_METHOD = local
ZP100_DSP_LICENSE = GPL-2.0
ZP100_DSP_INSTALL_STAGING = YES

# The ABI header, for the receivers and zp100d.
define ZP100_DSP_INSTALL_STAGING_CMDS
	$(INSTALL) -D -m 0644 $(@D)/zp100_dsp.h \
		$(STAGING_DIR)/usr/include/zp100_dsp.h
endef

$(eval $(kernel-module))
$(eval $(generic-package))
