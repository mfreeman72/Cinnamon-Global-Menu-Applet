# Cinnamon Global Menu

An applet for the Cinnamon panel that shows the menu bar of the focused window,
the way macOS does: the application name, then **File**, **Edit**, **View**, …
The menus open in the panel and run the application's own actions.

This repository is the spice package for
[cinnamon-spices-applets](https://github.com/linuxmint/cinnamon-spices-applets).
The folder `cinnamon-global-menu@mfreeman72/` is the part that repository takes,
and it holds JavaScript only.

## Requirements

- Cinnamon 6.4 or 6.6, on an X11 session. Wayland is not supported: window ids
  and focus tracking come from X11.
- `appmenu-gtk3-module`, so that GTK3 applications publish the menu bar they
  keep inside the window. It is a package in the Linux Mint and Ubuntu
  repositories:

  ```
  sudo apt install appmenu-gtk3-module
  ```

  Applications that publish their menus themselves work without it.

## Install

From Cinnamon Spices: right-click the panel, choose **Applets**, open the
**Download** tab, find **Cinnamon Global Menu** and install it. Then open the
**Manage** tab and add it to the panel.

By hand: copy the folder `cinnamon-global-menu@mfreeman72/` into
`~/.local/share/cinnamon/applets/`, then add the applet to the panel.

Turn on **Panel edit mode** and drag the applet to the left side of the panel,
next to the window list, as you would place the macOS menu bar.

Restart an application that was already running when `appmenu-gtk3-module` was
installed, so it publishes its menu bar.

## Optional GTK modules

Two small C libraries add menus the applet cannot read by itself: the icon
column of GTK3 menu bars, and the header bar menus of GTK4 applications. The
Spices repository accepts JavaScript only, so they live in their own
repository:

https://github.com/mfreeman72/Cinnamon-Global-Menu-Optional-Modules

The applet works without them. Install them only if you want those two cases.

## Settings and limits

Right-click the applet and choose **Configure**. The options and the programs
that cannot show their menus in the panel are described in
[`cinnamon-global-menu@mfreeman72/README.md`](cinnamon-global-menu@mfreeman72/README.md).

Messages from the applet go to `~/.xsession-errors` or to
`journalctl --user -f`.
