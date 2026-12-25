#!/bin/sh

set -eux

ARCH="$(uname -m)"

echo "Installing package dependencies..."
echo "---------------------------------------------------------------"

# The JDK is only needed to build jd-tray-agent; jre-openjdk conflicts with it.
if pacman -Q jre-openjdk >/dev/null 2>&1; then
	pacman -R --noconfirm jre-openjdk
fi

pacman -Syu --noconfirm \
	base-devel \
	desktop-file-utils \
	git \
	libxtst \
	wget \
	zsync \
    jq \
	pkgconf \
	gtk3 \
	libx11 \
	libayatana-appindicator \
	libdbusmenu-gtk3 \
	jdk-openjdk
	  
echo "Installing debloated packages..."
echo "---------------------------------------------------------------"
get-debloated-pkgs --add-common --prefer-nano

# Comment this out if you need an AUR package
#make-aur-package PACKAGENAME

# Build the AppIndicator tray helper and the Java agent that suppresses
# JDownloader's legacy AWT/XEmbed tray icon.
echo "Building jd-tray and jd-tray-agent..."
echo "---------------------------------------------------------------"
TRAY_BUILD="${TMPDIR:-/tmp}/jd-tray-build"
rm -rf "$TRAY_BUILD"
mkdir -p "$TRAY_BUILD/classes"

ASM_URL="https://repo1.maven.org/maven2/org/ow2/asm/asm/9.7.1/asm-9.7.1.jar"
ASM_SHA256="8cadd43ac5eb6d09de05faecca38b917a040bb9139c7edeb4cc81c740b713281"
wget --retry-connrefused --tries=30 "$ASM_URL" -O "$TRAY_BUILD/asm.jar"
echo "$ASM_SHA256  $TRAY_BUILD/asm.jar" | sha256sum -c -
bsdtar -xf "$TRAY_BUILD/asm.jar" -C "$TRAY_BUILD/classes"
find "$TRAY_BUILD/classes" -name 'module-info.class' -delete
rm -rf "$TRAY_BUILD/classes/META-INF"
javac -cp "$TRAY_BUILD/classes" -d "$TRAY_BUILD/classes" tray/JdTrayAgent.java
mkdir -p "$TRAY_BUILD/classes/META-INF"
cp tray/ASM-LICENSE.txt "$TRAY_BUILD/classes/META-INF/LICENSE-ASM.txt"
printf 'Manifest-Version: 1.0\nPremain-Class: jdtray.JdTrayAgent\n\n' > "$TRAY_BUILD/MANIFEST.MF"
jar cfm ./AppDir/bin/jd-tray-agent.jar "$TRAY_BUILD/MANIFEST.MF" -C "$TRAY_BUILD/classes" .

# shellcheck disable=SC2046
gcc -O2 -Wall -Wextra -Wno-deprecated-declarations -o ./AppDir/bin/jd-tray tray/jd-tray.c \
	$(pkg-config --cflags ayatana-appindicator3-0.1 dbusmenu-gtk3-0.4) \
	$(pkg-config --libs ayatana-appindicator3-0.1 dbusmenu-gtk3-0.4) \
	-lX11
chmod 755 ./AppDir/bin/jd-tray

# Only the JRE is needed in the AppImage.
pacman -R --noconfirm jdk-openjdk
pacman -S --noconfirm jre-openjdk

# If the application needs to be manually built that has to be done down here

wget --retry-connrefused --tries=30 "https://installer.jdownloader.org/JDownloader.jar" -O ./AppDir/bin/JDownloader.jar
