include $(TOPDIR)/rules.mk

PKG_NAME:=dawn-local
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=LICENSE
PKG_BUILD_FLAGS:=no-lto
PKG_BUILD_DIR:=$(BUILD_DIR)/dawn-local

# The DAWN source tree.  build-openwrt.sh passes the checkout it runs from on
# the make command line; default to the parent of this Makefile's directory so
# a direct SDK invocation builds the tree it lives in, not a hardcoded path.
SRC_DIR?=$(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)

PKG_VERSION:=$(shell git -C $(SRC_DIR) log -1 --format=%cd --date=format:%Y.%m.%d 2>/dev/null || echo 0.0.0)
# apk-tools 3.x only accepts -r<digits> as the tail of a version string, so a
# dirty suffix behind it is rejected and a letter in PKG_VERSION sorts above
# later clean builds of the same date.  Doubling the commit count leaves the
# odd release for a dirty tree: dirty(N) > clean(N), clean(N+1) > dirty(N),
# and every build is still newer than the last so the owc-agent installs it.
PKG_RELEASE:=$(shell count=$$(git -C $(SRC_DIR) rev-list --count HEAD 2>/dev/null || echo 1); if test -n "$$(git -C $(SRC_DIR) status --porcelain 2>/dev/null)"; then dirty=1; else dirty=0; fi; echo $$((count * 2 + dirty)))

# Memory auditing is a debugging aid; the daemon does not need it in production
CMAKE_OPTIONS += -DDAWN_MEMORY_AUDIT=OFF
# The test harnesses are not part of the package; do not compile them.
CMAKE_OPTIONS += -DDAWN_BUILD_TESTS=OFF

# Drop the unused sections from the binary
TARGET_CFLAGS += -ffunction-sections -fdata-sections
TARGET_LDFLAGS += -Wl,--gc-sections

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

define Package/dawn-local
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Wireless
  TITLE:=Decentralized wifi controller (local build)
  URL:=https://github.com/berlin-open-wireless-lab/DAWN.git
  DEPENDS:=+libubus +libubox +libblobmsg-json +libuci +libgcrypt +libiwinfo +umdns
  PROVIDES:=dawn
  CONFLICTS:=dawn
endef

define Package/dawn-local/description
  This package implements a decentralized wireless daemon, built from the
  local DAWN source tree instead of a released tarball.
endef

define Package/dawn-local/conffiles
/etc/config/dawn
endef

define Build/Prepare
	rm -rf $(PKG_BUILD_DIR)
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) $(SRC_DIR)/CMakeLists.txt $(SRC_DIR)/src $(SRC_DIR)/LICENSE $(PKG_BUILD_DIR)/
endef

define Package/dawn-local/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_INSTALL_DIR)/usr/sbin/dawn $(1)/usr/sbin/dawn
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/dawn.init $(1)/etc/init.d/dawn
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) $(SRC_DIR)/dawn-config $(1)/etc/config/dawn
endef

$(eval $(call BuildPackage,dawn-local))
