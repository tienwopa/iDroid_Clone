#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the location bridge (guest/location, arm64e, iOS SDK) into
# build/guest-location/idroid-locationd, ad hoc signed with its entitlements. The app puts it
# into the root's /usr/libexec at every boot (GuestFiles).
set -eu
cd "$(dirname "$0")/.."
O=build/guest-location
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -Wall -fobjc-arc \
  -framework Foundation -framework CoreLocation guest/location/idroid-locationd.m -o "$O/idroid-locationd"
codesign -f -s - --entitlements guest/location/entitlements.plist "$O/idroid-locationd" 2>/dev/null
ls -l "$O/idroid-locationd"
