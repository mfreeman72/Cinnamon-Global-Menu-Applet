// -*- mode: js; js-indent-level: 4; indent-tabs-mode: nil -*-
//
// A small client for the com.canonical.dbusmenu protocol.
//
// Cinnamon ships imports.ui.dbusMenu, but its menu item class calls a method on
// `this` before the superclass constructor runs, which throws on the JavaScript
// engine used by Cinnamon 6.x.  This module implements what the panel needs:
// read the menu layout, follow layout and property changes, and send clicks and
// open/close notifications back to the application.

const Gio = imports.gi.Gio;
const GLib = imports.gi.GLib;

const MENU_IFACE = 'com.canonical.dbusmenu';

// An application may register a menu before it serves it, and serve it empty
// while it is being built: Firefox registers its window with the registrar
// first and has the menu object a moment later.  Both are retried at this
// interval, this many times, so the panel waits for the menu instead of
// deciding the window has none.
const RETRY_INTERVAL_MS = 500;
const RETRY_ATTEMPTS = 20;

const INTERFACE_XML = `
<node>
    <interface name="com.canonical.dbusmenu">
        <method name="GetLayout">
            <arg type="i" name="parentId" direction="in"/>
            <arg type="i" name="recursionDepth" direction="in"/>
            <arg type="as" name="propertyNames" direction="in"/>
            <arg type="u" name="revision" direction="out"/>
            <arg type="(ia{sv}av)" name="layout" direction="out"/>
        </method>
        <method name="GetGroupProperties">
            <arg type="ai" name="ids" direction="in"/>
            <arg type="as" name="propertyNames" direction="in"/>
            <arg type="a(ia{sv})" name="properties" direction="out"/>
        </method>
        <method name="Event">
            <arg type="i" name="id" direction="in"/>
            <arg type="s" name="eventId" direction="in"/>
            <arg type="v" name="data" direction="in"/>
            <arg type="u" name="timestamp" direction="in"/>
        </method>
        <method name="AboutToShow">
            <arg type="i" name="id" direction="in"/>
            <arg type="b" name="needUpdate" direction="out"/>
        </method>
        <signal name="LayoutUpdated">
            <arg type="u" name="revision" direction="out"/>
            <arg type="i" name="parent" direction="out"/>
        </signal>
        <signal name="ItemsPropertiesUpdated">
            <arg type="a(ia{sv})" name="updatedProps" direction="out"/>
            <arg type="a(ias)" name="removedProps" direction="out"/>
        </signal>
    </interface>
</node>`;

const MenuProxy = Gio.DBusProxy.makeProxyWrapper(INTERFACE_XML);

// Proxy replies are usually unpacked to plain JavaScript values, but nested
// variants can survive; handle both.
function unwrap(value) {
    return (value && typeof value.deep_unpack === 'function') ? value.deep_unpack() : value;
}

function unwrapProperties(properties) {
    const result = {};
    for (const key in properties)
        result[key] = unwrap(properties[key]);
    return result;
}

/**
 * toBytes:
 * The bytes of an "ay" property, however the proxy unpacked it.
 */
function toBytes(value) {
    if (!value)
        return null;
    if (value instanceof Uint8Array)
        return value;
    if (typeof value.deep_unpack === 'function')
        return toBytes(value.deep_unpack());
    if (typeof value.length === 'number')
        return Uint8Array.from(value);
    return null;
}

/**
 * MenuItem:
 * One node of a menu tree, with the dbusmenu properties the panel uses.
 */
var MenuItem = class MenuItem {
    constructor(id, properties) {
        this.id = id;
        this.properties = properties || {};
        this.children = [];

        // Qt applications whose icons come from their own resources (MuseScore)
        // send the image itself, a PNG, in "icon-data" instead of an icon name.
        // The bytes stay off the tree the panel compares; a fingerprint of them
        // stays on it, so a changed icon still redraws the menu.
        const data = toBytes(this.properties['icon-data']);
        delete this.properties['icon-data'];
        Object.defineProperty(this, 'iconData', { value: data });
        this.iconKey = data ? GLib.compute_checksum_for_data(GLib.ChecksumType.MD5, data) : '';
    }

    get label() {
        const value = this.properties.label;
        if (typeof value !== 'string')
            return '';

        // Qt appends the item's shortcut to its label ("Quit\tCtrl+Q"); the
        // label itself is the part before the tab.
        return value.split('\t')[0];
    }

    get type() {
        return this.properties.type || '';
    }

    get childrenDisplay() {
        return this.properties['children-display'] || '';
    }

    get enabled() {
        return this.properties.enabled !== false;
    }

    get visible() {
        return this.properties.visible !== false;
    }

    get toggleType() {
        return this.properties['toggle-type'] || '';
    }

    get toggleState() {
        const value = this.properties['toggle-state'];
        return value === 1 || value === true;
    }

    get accel() {
        if (this.properties.accel)
            return this.properties.accel;

        // The shortcut a Qt application put into the label, if any.
        const label = this.properties.label;
        if (typeof label !== 'string')
            return '';
        const tab = label.indexOf('\t');
        return tab === -1 ? '' : label.slice(tab + 1).trim();
    }

    get iconName() {
        return this.properties['icon-name'] || '';
    }
};

/**
 * MenuClient:
 * Reads the menu of one application over D-Bus.
 *
 * @busName: the application's bus name (usually its unique name)
 * @busPath: the object path it exported the menu on
 * @onChanged: called whenever the application changed its menu
 */
var MenuClient = class MenuClient {
    constructor(busName, busPath, onChanged) {
        this._busName = busName;
        this._busPath = busPath;
        this._onChanged = onChanged || function () {};
        this._root = new MenuItem(0, {});
        this._proxy = null;
        this._refreshId = 0;
        this._retryId = 0;
        this._proxyAttempts = 0;
        this._emptyAttempts = 0;
        this._destroyed = false;
        this._lastLayout = null;
        this._signalIds = [];
        this._errorLogged = false;

        this._openProxy();
    }

    getRoot() {
        return this._root;
    }

    /**
     * Connect to the application's menu object, retrying while it does not
     * exist yet.  Without the retry a window that registered its menu before
     * the object was exported stayed without menus until the focus changed.
     */
    _openProxy() {
        if (this._destroyed)
            return;

        this._proxy = new MenuProxy(
            Gio.DBus.session, this._busName, this._busPath,
            (proxy, error) => {
                if (this._destroyed)
                    return;
                if (error) {
                    this._proxy = null;
                    this._retryProxy(error.message);
                    return;
                }
                this._connectSignals();
                this._proxyAttempts = 0;
                this.refresh();
            });
    }

    _retryProxy(message) {
        if (this._retryId)
            return;

        if (this._proxyAttempts >= RETRY_ATTEMPTS) {
            global.log('Global Menu: cannot read menus of ' + this._busName + ': ' + message);
            return;
        }

        this._proxyAttempts++;
        this._retryId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, RETRY_INTERVAL_MS, () => {
            this._retryId = 0;
            this._openProxy();
            return GLib.SOURCE_REMOVE;
        });
    }

    refresh() {
        if (!this._proxy || this._destroyed)
            return;

        this._proxy.GetLayoutRemote(0, -1, [], (result, error) => {
            if (this._destroyed)
                return;
            if (error) {
                // The window registered a menu that is not being served yet:
                // ask again shortly, as for one that is still empty.
                if (this._emptyAttempts < RETRY_ATTEMPTS) {
                    this._retryEmpty();
                } else if (!this._errorLogged) {
                    this._errorLogged = true;
                    global.log('Global Menu: reading the menu of ' + this._busName +
                               ' failed: ' + error.message);
                }
                return;
            }
            this._errorLogged = false;
            const root = this._build(unwrap(result[1]));

            // A menu that is served but still empty is being filled in; ask
            // again shortly rather than show nothing.
            if (root.children.length === 0)
                this._retryEmpty();
            else
                this._emptyAttempts = 0;

            // Applications send a layout update for every little change; only
            // redraw the panel when the tree really differs.
            const text = JSON.stringify(root);
            if (text === this._lastLayout)
                return;
            this._lastLayout = text;

            this._root = root;
            this._onChanged();
        });
    }

    _retryEmpty() {
        if (this._retryId || this._emptyAttempts >= RETRY_ATTEMPTS)
            return;

        this._emptyAttempts++;
        this._retryId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, RETRY_INTERVAL_MS, () => {
            this._retryId = 0;
            this.refresh();
            return GLib.SOURCE_REMOVE;
        });
    }

    sendEvent(id, eventId, data, timestamp) {
        if (!this._proxy || this._destroyed)
            return;
        this._proxy.EventRemote(id, eventId, data || new GLib.Variant('i', 0), timestamp || 0,
            () => {});
    }

    aboutToShow(id) {
        if (!this._proxy || this._destroyed)
            return;
        this._proxy.AboutToShowRemote(id, (result, error) => {
            if (!error && result && result[0])
                this._scheduleRefresh();
        });
    }

    destroy() {
        this._destroyed = true;
        if (this._refreshId) {
            GLib.source_remove(this._refreshId);
            this._refreshId = 0;
        }
        if (this._retryId) {
            GLib.source_remove(this._retryId);
            this._retryId = 0;
        }
        if (this._proxy) {
            for (const id of this._signalIds)
                this._proxy.disconnectSignal(id);
            this._signalIds = [];
            this._proxy = null;
        }
        this._root = new MenuItem(0, {});
        this._lastLayout = null;
    }

    _connectSignals() {
        this._signalIds.push(this._proxy.connectSignal('LayoutUpdated',
            () => this._scheduleRefresh()));
        this._signalIds.push(this._proxy.connectSignal('ItemsPropertiesUpdated',
            () => this._scheduleRefresh()));
    }

    _scheduleRefresh() {
        if (this._refreshId || this._destroyed)
            return;
        this._refreshId = GLib.timeout_add(GLib.PRIORITY_DEFAULT, 30, () => {
            this._refreshId = 0;
            this.refresh();
            return GLib.SOURCE_REMOVE;
        });
    }

    _build(node) {
        const [id, properties, children] = node;
        const item = new MenuItem(id, unwrapProperties(properties));
        for (const child of children || [])
            item.children.push(this._build(unwrap(child)));
        return item;
    }
};
