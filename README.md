#  Unofficial JDownloader 2 - AppImage 🐧

[![GitHub Downloads](https://img.shields.io/github/downloads/Shikakiben/JDownloader2-AppImage/total?logo=github&label=GitHub%20Downloads)](https://github.com/Shikakiben/JDownloader2-AppImage/releases/latest)
[![CI Build Status](https://github.com//Shikakiben/JDownloader2-AppImage/actions/workflows/appimage.yml/badge.svg)](https://github.com/Shikakiben/JDownloader2-AppImage/releases/latest)

<p align="center">
  <img src="https://jdownloader.org/_media/knowledge/wiki/jdownloader.png" width="128" />
</p>

* Official site: https://jdownloader.org

* [Latest Stable Release](https://github.com/Shikakiben/JDownloader2-AppImage/releases/latest)

---

### Linux system tray (hack)

JDownloader's built-in tray icon (Java AWT/XEmbed) does not work reliably on modern Linux desktops, especially GNOME Wayland. To work around this, this AppImage:

* starts `jd-tray`, a small GTK3 StatusNotifierItem/AppIndicator helper that provides a working tray icon and menu (localized labels, JD theme menu icons, window toggle, download controls, clipboard/premium/reconnect/speed options, password and silent mode);
* loads `jd-tray-agent.jar` through `-javaagent` to block JD's legacy AWT tray icon while keeping its tray logic (`TrayExtension`) active, so close-to-tray, start minimized and the tray options in JD's settings still work;
* enables JD's local (localhost-only) API so the helper can control downloads, and reads JD's language setting for the tray labels.

Notes:
* On GNOME, the AppIndicator extension (`appindicatorsupport@rgcjonas.gmail.com`) is required.
* GNOME reserves left-click for the menu; the JD "single click toggles window" option is therefore triggered by double-click on GNOME (single click on panels that send `Activate`).
* Minimize-to-tray from the window's minimize button is disabled on Linux (JD's option is greyed out and forced to taskbar).
* The tray icon and menu icons can be overridden with `JD_TRAY_ICON` and `JD_TRAY_ICONS_DIR`.

The helper and agent are built from the [`tray/`](tray/) sources; JD's tray settings stay in JDownloader's own settings.

---

AppImage made using [quick-sharun](https://github.com/pkgforge-dev/Anylinux-AppImages/blob/main/useful-tools/quick-sharun.sh), which makes it extremely easy to turn any binary into a portable package without using containers or similar tricks.

**This AppImage bundles everything and should work on any linux distro, even on musl based ones.**

This AppImage can work **without FUSE** at all thanks to the [uruntime](https://github.com/VHSgunzo/uruntime)

This AppImage is also supplied with a self-updater by default, so any updates to this application won't be missed, you will be prompted for permission to check for updates and if agreed you will then be notified when a new update is available.

The self-updater is disabled by default when AppImage managers like [am](https://github.com/ivan-hc/AM), [soar](https://github.com/pkgforge/soar) or [dbin](https://github.com/xplshn/dbin) are present, since those manage AppImage updates.

I recommend using AM:

* [AM](https://github.com/ivan-hc/AM) `am -i jdownloader2` or `appman -i jdownloader2 `

or:

* [AM-GUI](https://github.com/Shikakiben/AM-GUI)  simply search "jdownloader2" and install it


---
More at: [AnyLinux-AppImages](https://pkgforge-dev.github.io/Anylinux-AppImages/)
