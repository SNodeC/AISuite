include $(TOPDIR)/rules.mk

PKG_NAME:=aisuite
PKG_VERSION:=$(or $(AISUITE_PACKAGE_VERSION),$(shell cat "$(AISUITE_SOURCE_DIR)/VERSION"))
PKG_RELEASE:=$(or $(AISUITE_PACKAGE_RELEASE),1)
PKG_MAINTAINER:=Volker Christian <me@vchrist.at>
PKG_LICENSE:=MIT OR LGPL-3.0-or-later
PKG_LICENSE_FILES:=LICENSE LICENSE-MIT LICENSE-LGPL-3.0-or-later
PKG_BUILD_DEPENDS:=nlohmannjson openssl snode.c
PKG_BUILD_PARALLEL:=1

AISUITE_FEATURES:=ANTHROPIC CODEX_FRONTEND_TLS CODEX_FRONTEND_WEBSOCKET CODEX_FRONTEND_RFCOMM
PKG_PREPARED_DEPENDS:=CONFIG_AISUITE_BUILD_FRONTEND_SDK
PKG_CONFIG_DEPENDS:=$(foreach feature,$(AISUITE_FEATURES),CONFIG_AISUITE_ENABLE_$(feature))
CMAKE_BINARY_SUBDIR:=openwrt-build

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

# The SDK remaps the build tree. Also remap __FILE__ in staged headers.
TARGET_CXXFLAGS+= -ffile-prefix-map=$(STAGING_DIR)=

# The catalog SDK runs on Linux x86_64 for every target. Use its host only
# for the npm archive, including targets that cannot run Node.js.
ifdef CONFIG_AISUITE_BUILD_FRONTEND_SDK
NODE_HOST:=node-v22.23.2-linux-x64
define Download/nodebin
  URL:=https://nodejs.org/download/release/v22.23.2
  FILE:=$(NODE_HOST).tar.gz
  HASH:=b294a556e639d64338823920e5866c21c02741742d2e1529ee1a225c1ec9252a
endef
$(eval $(call Download,nodebin))
TARGET_PATH_PKG:=$(PKG_BUILD_DIR)/$(NODE_HOST)/bin:$(TARGET_PATH_PKG)
endif

JSON_CMAKE_STAGE:=$(PKG_BUILD_DIR)/.ci/nlohmann_json
CMAKE_OPTIONS += -DBUILD_PACKAGING_TESTS=OFF -DBUILD_DEVELOPMENT_TESTS=OFF \
  -DCMAKE_SKIP_RPATH=FALSE -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY \
  -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_CXX_STANDARD_LIBRARIES=-latomic -DAISUITE_BUILD_APPS=ON \
  $(call cmake_bool,CONFIG_AISUITE_BUILD_FRONTEND_SDK,AISUITE_BUILD_FRONTEND_SDK) \
  -Dnlohmann_json_DIR="$(JSON_CMAKE_STAGE)/share/cmake/nlohmann_json" \
  $(foreach feature,$(AISUITE_FEATURES),$(call cmake_bool,CONFIG_AISUITE_ENABLE_$(feature),AISUITE_ENABLE_$(feature)))

define Build/Prepare
	test -d "$(AISUITE_SOURCE_DIR)"
	mkdir -p "$(PKG_BUILD_DIR)"
	bash -o pipefail -c 'tar -C "$(AISUITE_SOURCE_DIR)" --exclude=.git -cf - . | tar -C "$(PKG_BUILD_DIR)" -xf -'
endef

define Build/Configure
	$(if $(NODE_HOST),$(TAR) -xzf $(DL_DIR)/$(NODE_HOST).tar.gz -C "$(PKG_BUILD_DIR)")
	sh "$(CURDIR)/../snode.c/stage-nlohmann-json.sh" "$(STAGING_DIR)" "$(JSON_CMAKE_STAGE)"
	$(call Build/Configure/Default)
	# The SDK may remove the cache immediately after compilation.
	$(if $(AISUITE_PACKAGE_VERSION),$(INSTALL_DATA) "$(CMAKE_BINARY_DIR)/CMakeCache.txt" "$(TOPDIR)/tmp/aisuite.cache")
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr
	$(CP) $(PKG_INSTALL_DIR)/usr/include $(PKG_INSTALL_DIR)/usr/lib $(1)/usr/
	$(if $(CONFIG_AISUITE_BUILD_FRONTEND_SDK),$(CP) $(PKG_INSTALL_DIR)/usr/share $(1)/usr/)
endef

define Package/aisuite
  SECTION:=net
  CATEGORY:=Network
  TITLE:=AISuite Codex bridge and controller
  URL:=https://github.com/SNodeC/AISuite
  DEPENDS:=+libstdcpp +libgcc +snodec-net-un-stream-legacy +snodec-net-stdio-stream \
    +snodec-net-in-stream-legacy +snodec-net-in6-stream-legacy \
    +AISUITE_ENABLE_CODEX_FRONTEND_TLS:snodec-net-in-stream-tls \
    +AISUITE_ENABLE_CODEX_FRONTEND_TLS:snodec-net-in6-stream-tls \
    +AISUITE_ENABLE_CODEX_FRONTEND_RFCOMM:snodec-net-rc-stream-legacy \
    +AISUITE_ENABLE_CODEX_FRONTEND_RFCOMM:snodec-net-rc-stream-tls \
    +AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET:snodec-websocket-client \
    +AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET:snodec-websocket-server \
    +AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET:snodec-http-server-express \
    +AISUITE_ENABLE_ANTHROPIC:snodec-http-client +AISUITE_ENABLE_ANTHROPIC:snodec-http-server \
    +AISUITE_ENABLE_ANTHROPIC:snodec-net-in-stream-tls +AISUITE_ENABLE_ANTHROPIC:libopenssl \
    +AISUITE_ENABLE_ANTHROPIC:ca-bundle
endef

define Package/aisuite/config
  source "$(CURDIR)/Config.in"
endef

define Package/aisuite/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_INSTALL_DIR)/usr/bin/codex-bridge $(PKG_INSTALL_DIR)/usr/bin/codex-controller $(1)/usr/bin/
	for app in $(1)/usr/bin/*; do \
		rpath=`$(STAGING_DIR_HOST)/bin/patchelf --print-rpath "$$$$app" | sed 's#$(STAGING_DIR)/#/#g'`; \
		$(STAGING_DIR_HOST)/bin/patchelf --set-rpath "$$$$rpath" "$$$$app" || exit 1; \
	done
endef

$(eval $(call BuildPackage,aisuite))

# Use the SDK's per-package staging tree, including dynamically loaded plugins.
# Both packers consume Package/.../DEPENDS. EXTRA_DEPENDS would leave duplicate
# unversioned entries in 24.10 IPKs, unlike the 25.12 APK formatter.
ifndef DUMP
define BindSNodeC
$(PACK_$(1)) $(PKG_INFO_DIR)/$(1).provides: $(PKG_BUILD_DIR)/.pkgdir/$(1).depends
$(PKG_BUILD_DIR)/.pkgdir/$(1).depends: $(PKG_BUILD_DIR)/.pkgdir/$(1).installed
	bash ./snodec-depends.sh "$(TARGET_CROSS)readelf" "$$(@:.depends=)" "$(SNODEC_VERSION)" "$(Package/$(1)/DEPENDS)" > "$$@.tmp"
	mv "$$@.tmp" "$$@"
Package/$(1)/DEPENDS = $$(file <$(PKG_BUILD_DIR)/.pkgdir/$(1).depends)
endef
$(eval $(call BindSNodeC,aisuite))
endif
