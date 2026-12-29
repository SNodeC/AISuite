#!/bin/sh
set -eu
recipe="$SDK_DIR/package/aisuite"
snodec=$(printf '%s' "$DEPENDENCIES_JSON" | jq -er '
    if length == 1 and .[0].package == "snodec" and (.[0].version | test("^7[.][0-9]+[.][0-9]+$"))
        and (.[0].revision | tostring | test("^[1-9][0-9]*$")) then
        "\(.[0].version)-r\(.[0].revision)"
    else error("Expected the resolved snodec dependency") end')
mkdir "$recipe"
cp -R "$CI_DIR/openwrt/." "$recipe/"
{
    printf 'AISUITE_PACKAGE_VERSION:=%s\n' "$PACKAGE_VERSION"
    printf 'AISUITE_PACKAGE_RELEASE:=%s\n' "$PACKAGE_RELEASE"
    printf 'AISUITE_SOURCE_DIR:=%s\n' "$SOURCE_DIR"
    printf 'SNODEC_VERSION:=%s\n' "$snodec"
    cat "$CI_DIR/openwrt/Makefile"
} > "$recipe/Makefile"
