# Cinnamon Global Menu

A panel applet that shows the menu bar of the focused window in the Cinnamon panel, the way macOS does: the application name followed by **File**, **Edit**, **View**, … for whichever window has focus. It is compatible with GTK 3 and 4 menus, including header bar menu buttons (which uses a keyword system to decide which menu the button’s options should be placed in).

Requirements

- Cinnamon 5.x/6.x on an **X11** session (Wayland is not supported: window ids and focus tracking come from X11).
- `appmenu-gtk3-module` (`sudo apt-get install appmenu-gtk3-module`) so that GTK applications export their in-window menu bar.
- `gcc` and `libgtk-3-dev` to build the small GTK module that exposes header bar menus (`sudo apt-get install gcc libgtk-3-dev`). Without them the header bar menu is unavailable to the global menu.

## Install

```
sudo apt-get install appmenu-gtk3-module  # install Ubuntu's appmenu module
sudo apt-get install gcc libgtk-3-dev     # install compiler for building Cinnamon Global Menu Applet's libraries
bash ./install.sh                         # install the applet
```

Then put it on the panel:

1. Right-click the panel → **Applets**.
2. Select **Cinnamon Global Menu** → **Click + to add to panel**.
3. Right-click the panel, enable **Panel edit mode**, and drag the global menu applet to your preferred location on the panel. Don’t forget to turn off Panel edit mode before use.

Right-click the applet → **Configure** for its options:

The applet settings are grouped into three sections:

## Uninstall

Remove it from the panel:

1. Right-click the panel → **Applets**.
2. Select **Cinnamon Global Menu** → **Click - to remove from panel**.

```
sudo apt-get purge appmenu-gtk3-module  # completely remove Ubuntu's appmenu module
sudo apt-get purge gcc libgtk-3-dev     # completely remove compiler for building Cinnamon Global Menu Applet's libraries
sudo apt-get autoremove                 # remove compiler dependencies (WARNING: May also remove other packages if your computer thinks they aren't necessary)
bash ./install.sh --uninstall           # remove the applet
```

## Settings

**Application menu**

| Option | Effect |
| --- | --- |
| Show application name | Show the application name before the menus |
| Bold application name | Draw the application name in bold (only when Show application name is on, and if the panel font isn’t already bold) |
| Show application icon | Show the application icon before the name (only when Show application name is on) |

**System menu**

| Option | Effect |
| --- | --- |
| Show the system menu | Show the system's own entries at the left of the menu bar |
| System menu icon | The icon of the system menu button (only when Show the system menu is on) |
| Application icon as the system menu icon | Show the focused application's icon on the system menu button, and leave it out of the Application menu (only when Show the system menu is on) |
| Icon size | Size of the system menu and application icons, in pixels (0 sizes them with the panel’s settings) |
| Software Manager program | Command to run a Software Manager of your choice, other than Mint’s default Softare Manager. This can be used with Synaptic Package Manager, Gnome Softare, etc. (only when Show the system menu is on) |

**Ignored applications**

| Option | Effect |
| --- | --- |
| Applications to leave alone | Programs whose menu should stay in their own window, separated by commas. |

### 

### Known incompatible programs

Some programs cannot appear in the panel at all, and keep their menus where they are:

- **Applications that opt out of global menus**
- **Programs with their own toolkit**
- **GTK2 programs**
- **Programs run as administrator**

### Other limitations

Some libadwaita programs put graphical button layouts in their menu buttons instead of just text (the new terminal used in Linux Mint 27 is one of these). I have not been able to translate that type of layout into something that can fit nicely in a global menu. In this applet's current state, the text from the menu will show up, but the buttons will not. I recommend placing the name of any program that has this type of button layout in its menu into the Ignored Applications list in the settings.
