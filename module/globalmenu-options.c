/*
 * globalmenu-options — a GTK3 module that publishes a window's "primary menu".
 *
 * Applications with a header bar keep their menus in a GtkMenuButton ("the
 * hamburger"): a GMenuModel attached with gtk_menu_button_set_menu_model(), or
 * a GtkPopover filled with GtkModelButtons.  Neither is exported over D-Bus by
 * GTK, so the panel cannot see it from outside the process.
 *
 * This module loads into the application (same mechanism as
 * appmenu-gtk3-module: XSettings' gtk-modules list), finds the menu button that
 * looks like the primary menu, and exports it as a GMenuModel wrapped in a
 * single "Options" entry.  The menu object path is then registered with the
 * applet's registry service so the applet can pick it up for the focused
 * window.
 *
 * Exported layout:
 *
 *   /org/cinnamon/GlobalMenu/options/<n>   (org.gtk.Menus)
 *     "Options" -> :submenu -> the application's own menu model
 *
 * Menu items keep the application's own action names (app.*, win.*), which GTK
 * already exports over org.gtk.Actions, so activating an item from the panel
 * runs the same code path as clicking it in the header bar.
 */

#define _GNU_SOURCE

#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <dlfcn.h>
#include <string.h>

#define OPTIONS_SERVICE "org.cinnamon.GlobalMenu"
#define OPTIONS_OBJECT "/org/cinnamon/GlobalMenu"
#define OPTIONS_IFACE "org.cinnamon.GlobalMenu.Options"
#define EXPORT_PREFIX "/org/cinnamon/GlobalMenu/options/"
#define DATA_KEY "globalmenu-options"
#define CHECK_KEY "globalmenu-options-checks"

/* A bookmark entry of the desktop's menu bar.  Its location is resolved from
 * the GTK bookmarks file, because Nemo's own handler cannot run in the desktop
 * application (see bookmark_uri_for_item). */
#define BOOKMARK_URI_KEY "globalmenu-bookmark-uri"

/* Windows without a menu button are scanned a few times (the button may be
 * built after the window is shown) and then left alone. */
#define MAX_CHECKS 10

/* Widget trees are shallow; this only guards against pathological menus. */
#define MAX_DEPTH 12

/* A menu with fewer items than this is a mode selector, not a menu. */
#define MIN_SCORE 2

/* Actions that mark the primary menu of a header bar application. */
static const char *const PRIMARY_ACTIONS[] = {
    "about", "help", "preferences", "shortcuts", "keyboard-shortcuts", "quit", NULL,
};

typedef struct {
    GtkWindow *window;      /* weak reference */
    guint xid;
    char *path;
    guint export_id;
    GMenu *wrapper;         /* "Options" -> chosen menu */
    GMenu *built;           /* menu built from widgets, NULL for model buttons */
    GtkMenuButton *button;  /* weak reference to the chosen button */
    GtkMenu *popup_menu;    /* weak: a menu the application pops up itself */
    gboolean self_shown;    /* the menu is shown by the application, not the button */
    GMenuModel *source;     /* chosen model, owned */
    gboolean widget_based;
    gboolean menubar_based;  /* exported from a GtkMenuBar, not a menu button */
    gboolean registered;
    gboolean button_hidden;  /* hidden while the panel shows its menu */
    gboolean registering;
    guint attempts;

    /* Menus that exist only as widgets carry no action names: their items
     * activate the button they were built from instead. */
    GSimpleActionGroup *actions;
    guint actions_export_id;
    GPtrArray *buttons;     /* GWeakRef* to those buttons, one per item */
    GArray *toggles;        /* gboolean per item: whether it shows a check */
} WindowOptions;

static GDBusConnection *session = NULL;
static guint next_window_id = 0;

/* Whether the applet's registry is on the bus.  Without it there is nowhere to
 * put a menu that is taken out of an application, so the application keeps it. */
static gboolean applet_present = FALSE;

/* --------------------------------------------------------------------- */
/* Menu inspection                                                        */
/* --------------------------------------------------------------------- */

static gboolean is_primary_action(const char *action)
{
    const char *dot;
    int i;

    if (action == NULL)
        return FALSE;

    dot = strrchr(action, '.');
    action = dot != NULL ? dot + 1 : action;

    for (i = 0; PRIMARY_ACTIONS[i] != NULL; i++) {
        if (strcmp(action, PRIMARY_ACTIONS[i]) == 0)
            return TRUE;
    }
    return FALSE;
}

/*
 * is_primary_label:
 * The same mark as is_primary_action, for menus that carry no action names and
 * whose items are recognised by their text instead.
 */
static gboolean is_primary_label(const char *label)
{
    char *folded;
    char *spaced;
    gboolean primary = FALSE;
    int i;

    if (label == NULL)
        return FALSE;

    folded = g_utf8_strdown(label, -1);
    spaced = g_strdelimit(g_strdup(folded), "-_", ' ');

    for (i = 0; PRIMARY_ACTIONS[i] != NULL && !primary; i++) {
        char *word = g_strdelimit(g_strdup(PRIMARY_ACTIONS[i]), "-", ' ');

        if (g_strrstr(folded, PRIMARY_ACTIONS[i]) != NULL
            || g_strrstr(spaced, word) != NULL)
            primary = TRUE;
        g_free(word);
    }

    g_free(spaced);
    g_free(folded);

    return primary;
}

/*
 * model_score:
 * Rough measure of "how much of a menu is this": one point per item, plus a
 * large bonus for the About/Help/Preferences/Quit style entries that only the
 * primary menu carries - by action name, or by label for menus without actions.
 * Only items at the top of a menu earn the bonus: a split button that offers a
 * long list of recent files must not look like the main menu.
 */
static int model_score(GMenuModel *model, int depth)
{
    int n, total, i;

    if (model == NULL || depth > 6)
        return 0;

    n = g_menu_model_get_n_items(model);
    total = n;

    for (i = 0; i < n; i++) {
        GVariant *action = g_menu_model_get_item_attribute_value(model, i, "action", NULL);
        GVariant *label = g_menu_model_get_item_attribute_value(model, i, "label", NULL);
        GMenuLinkIter *links;
        const char *link_type;
        GMenuModel *link_model;

        if (depth == 0) {
            if (action != NULL && g_variant_is_of_type(action, G_VARIANT_TYPE_STRING)
                && is_primary_action(g_variant_get_string(action, NULL)))
                total += 50;
            else if (label != NULL && g_variant_is_of_type(label, G_VARIANT_TYPE_STRING)
                     && is_primary_label(g_variant_get_string(label, NULL)))
                total += 50;
        }

        if (action != NULL)
            g_variant_unref(action);
        if (label != NULL)
            g_variant_unref(label);

        links = g_menu_model_iterate_item_links(model, i);
        while (g_menu_link_iter_get_next(links, &link_type, &link_model)) {
            /* Sections do not nest: their items are still the same menu level. */
            int child = strcmp(link_type, "section") == 0 ? depth : depth + 1;

            total += model_score(link_model, child);
            g_object_unref(link_model);
        }
        g_object_unref(links);
    }

    return total;
}

/*
 * Menus that exist only as widgets
 *
 * A GtkMenuButton whose popover came from a GMenuModel has no readable model in
 * GTK 3, but the popover still shows the structure: it is a GtkStack with one
 * page per menu.  Submenu entries are buttons with a "menu-name" property that
 * names the page to open, and each submenu page starts with a button that leads
 * back to its parent.  Sections are GtkMenuSectionBox widgets separated by
 * GtkSeparator widgets.
 *
 * Meld builds its header menu this way, so the menu is rebuilt from those
 * widgets instead of being flattened into a single list.
 */

static GtkWidget *find_stack(GtkWidget *widget, int depth)
{
    GList *children, *child;
    GtkWidget *found = NULL;

    if (widget == NULL || depth > MAX_DEPTH)
        return NULL;
    if (GTK_IS_STACK(widget))
        return widget;
    if (!GTK_IS_CONTAINER(widget))
        return NULL;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL && found == NULL; child = child->next)
        found = find_stack(GTK_WIDGET(child->data), depth + 1);
    g_list_free(children);
    return found;
}

static GtkWidget *first_model_button(GtkWidget *widget, int depth)
{
    GList *children, *child;
    GtkWidget *found = NULL;

    if (widget == NULL || depth > MAX_DEPTH)
        return NULL;
    if (GTK_IS_MODEL_BUTTON(widget))
        return widget;
    if (!GTK_IS_CONTAINER(widget))
        return NULL;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL && found == NULL; child = child->next)
        found = first_model_button(GTK_WIDGET(child->data), depth + 1);
    g_list_free(children);
    return found;
}

/*
 * resolve_page:
 * Submenu pages are named in the stack; popovers that predate that only carry
 * the submenu title on their first button, which is what the entry uses.
 */
static GtkWidget *resolve_page(GtkStack *stack, const char *name)
{
    GList *children, *child;
    GtkWidget *page;

    if (stack == NULL || name == NULL || name[0] == '\0')
        return NULL;

    page = gtk_stack_get_child_by_name(stack, name);
    if (page != NULL)
        return page;

    children = gtk_container_get_children(GTK_CONTAINER(stack));
    for (child = children; child != NULL; child = child->next) {
        GtkWidget *candidate = GTK_WIDGET(child->data);
        GtkWidget *button = first_model_button(candidate, 0);
        char *text = NULL;

        if (button != NULL)
            g_object_get(button, "text", &text, NULL);
        if (text != NULL && strcmp(text, name) == 0) {
            g_free(text);
            page = candidate;
            break;
        }
        g_free(text);
    }
    g_list_free(children);
    return page;
}

typedef struct {
    GMenu *out;
    GMenu *section;
    GtkStack *stack;
    GtkWidget *page;         /* page being read, to spot its back button */
    GtkWidget *chain[16];    /* pages above this one */
    int chain_length;
    int depth;
    GPtrArray *buttons;      /* GWeakRef* for every item added */
    GArray *toggles;         /* gboolean per item */
    gboolean bookmarks;      /* bookmark entries open their location in Nemo */
    gboolean desktop;        /* the Nemo desktop's own menu bar */
} PageBuilder;

static void flush_section(PageBuilder *builder)
{
    if (g_menu_model_get_n_items(G_MENU_MODEL(builder->section)) == 0)
        return;

    g_menu_append_section(builder->out, NULL, G_MENU_MODEL(builder->section));
    g_object_unref(builder->section);
    builder->section = g_menu_new();
}

/* Is this page one we are already inside?  Then its entry is the "back" item. */
static gboolean is_ancestor(PageBuilder *builder, GtkWidget *page)
{
    int i;

    if (page == builder->page)
        return TRUE;
    for (i = 0; i < builder->chain_length; i++) {
        if (builder->chain[i] == page)
            return TRUE;
    }
    return FALSE;
}

static void walk_items(PageBuilder *builder, GtkWidget *widget, int depth);

static void add_model_button(PageBuilder *builder, GtkWidget *widget)
{
    char *text = NULL;
    char *action = NULL;
    char *menu_name = NULL;
    GIcon *icon = NULL;
    GVariant *target = NULL;
    gboolean active = FALSE;
    gint role = 0;
    GMenuItem *item;

    g_object_get(widget, "text", &text, "icon", &icon, "role", &role,
                 "active", &active, "menu-name", &menu_name, NULL);

    if (GTK_IS_ACTIONABLE(widget)) {
        const char *name = gtk_actionable_get_action_name(GTK_ACTIONABLE(widget));
        if (name != NULL)
            action = g_strdup(name);
        target = gtk_actionable_get_action_target_value(GTK_ACTIONABLE(widget));
        if (target != NULL)
            g_variant_ref_sink(target);
    }

    /* A button that opens another page is a submenu. */
    if (action == NULL && menu_name != NULL && menu_name[0] != '\0') {
        GtkWidget *page = resolve_page(builder->stack, menu_name);

        if (page != NULL && !is_ancestor(builder, page)
            && builder->depth < MAX_DEPTH) {
            PageBuilder sub;

            sub.out = g_menu_new();
            sub.section = g_menu_new();
            sub.stack = builder->stack;
            sub.page = page;
            sub.chain_length = builder->chain_length + 1;
            sub.depth = builder->depth + 1;
            sub.buttons = builder->buttons;   /* submenu items activate their own buttons */
            sub.toggles = builder->toggles;
            sub.bookmarks = builder->bookmarks;
            sub.desktop = builder->desktop;
            if (builder->chain_length < 15) {
                memcpy(sub.chain, builder->chain,
                       sizeof(sub.chain[0]) * builder->chain_length);
                sub.chain[builder->chain_length] = builder->page;
            }

            walk_items(&sub, page, 0);
            flush_section(&sub);
            g_menu_append_submenu(builder->section, text != NULL ? text : "",
                                  G_MENU_MODEL(sub.out));
            g_object_unref(sub.out);
            g_object_unref(sub.section);
            goto done;
        }

        /* Everything else with a page name is the entry back to the parent. */
        goto done;
    }

    if (text == NULL && action == NULL)
        goto done;

    /*
     * The button knows which action it runs, not us: GTK builds popovers from
     * a model with an internal tracker and never sets an action name on the
     * buttons.  Export an action of our own and press the real button instead,
     * which runs exactly what the application would run.
     */
    {
        GWeakRef *ref = g_new0(GWeakRef, 1);
        char *name = g_strdup_printf("unity.item%u", builder->buttons->len);
        gboolean toggles = (role == 1 || role == 2);

        g_weak_ref_init(ref, G_OBJECT(widget));
        g_ptr_array_add(builder->buttons, ref);
        g_array_append_val(builder->toggles, toggles);

        item = g_menu_item_new(text != NULL ? text : "", name);
        g_free(name);
    }
    if (icon != NULL)
        g_menu_item_set_icon(item, icon);
    /* GtkButtonRole: 0 normal, 1 check, 2 radio. */
    if (role == 1 || role == 2)
        g_menu_item_set_attribute_value(item, "toggle-state",
                                        g_variant_new_int32(active ? 1 : 0));

    g_menu_append_item(builder->section, item);
    g_object_unref(item);

done:
    g_free(text);
    g_free(action);
    g_free(menu_name);
    if (icon != NULL)
        g_object_unref(icon);
    if (target != NULL)
        g_variant_unref(target);
}

static void walk_items(PageBuilder *builder, GtkWidget *widget, int depth)
{
    GList *children, *child;

    if (widget == NULL || depth > MAX_DEPTH)
        return;

    if (GTK_IS_SEPARATOR(widget)) {
        flush_section(builder);
        return;
    }

    if (GTK_IS_MODEL_BUTTON(widget)) {
        add_model_button(builder, widget);
        return;
    }

    if (!GTK_IS_CONTAINER(widget))
        return;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL; child = child->next)
        walk_items(builder, GTK_WIDGET(child->data), depth + 1);
    g_list_free(children);
}

/*
 * Menus made of GtkMenu widgets
 *
 * Older applications (Bulky, Warpinator) attach a plain GtkMenu to a header bar
 * button with gtk_menu_button_set_popup(): there is no menu model and no
 * popover to read, only GtkMenuItem widgets whose handlers live in the
 * application.  They are exported like popover items, with actions of our own
 * that activate the item.
 */

static char *descendant_label(GtkWidget *widget, int depth)
{
    GList *children, *child;
    char *text = NULL;

    if (widget == NULL || depth > 8)
        return NULL;

    if (GTK_IS_LABEL(widget)) {
        const char *label = gtk_label_get_text(GTK_LABEL(widget));

        if (label != NULL && label[0] != '\0')
            return g_strdup(label);
    }

    if (!GTK_IS_CONTAINER(widget))
        return NULL;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL && text == NULL; child = child->next)
        text = descendant_label(GTK_WIDGET(child->data), depth + 1);
    g_list_free(children);

    return text;
}

static char *menu_item_text(GtkMenuItem *item)
{
    const char *label = gtk_menu_item_get_label(item);

    /*
     * A GtkImageMenuItem with use-stock set keeps the stock id as its label
     * and shows the stock item's own text.  Xiphos gives its Quit entry the id
     * "gtk-quit" (and its other entries ordinary labels), which the panel
     * would otherwise show literally instead of "Quit".
     */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    if (label != NULL && GTK_IS_IMAGE_MENU_ITEM(item)
        && gtk_image_menu_item_get_use_stock(GTK_IMAGE_MENU_ITEM(item))) {
        GtkStockItem stock;

        if (gtk_stock_lookup(label, &stock) && stock.label != NULL)
            return g_strdup(stock.label);
    }
    G_GNUC_END_IGNORE_DEPRECATIONS

    if (label != NULL && label[0] != '\0')
        return g_strdup(label);

    return descendant_label(gtk_bin_get_child(GTK_BIN(item)), 0);
}

static void walk_menu_shell(PageBuilder *builder, GtkWidget *shell, int depth);

/*
 * bookmark_uri_for_item:
 * The location of a bookmark menu entry of Nemo.
 *
 * Nemo builds these entries from the GTK bookmarks file, in file order, with
 * action names "dynamic<index>".  The desktop window's own handler opens the
 * bookmark by asking for a new window, and NemoDesktopApplication.create_window
 * returns NULL, which trips an assertion inside Nemo; the entry is therefore
 * opened in a real Nemo window by the module instead.  The location is read
 * from the same file Nemo read, preferring the entry whose name is the label
 * the menu shows and falling back to the action's index.  A bookmark entry
 * whose location cannot be found returns an empty string: it is never handed
 * back to Nemo's handler, which would abort.
 */
static char *bookmark_uri_for_item(GtkMenuItem *item, const char *label)
{
    GtkAction *action;
    const char *name;
    char *path, *contents = NULL, **lines;
    char *uri = NULL, *by_name = NULL;
    guint64 index = G_MAXUINT64;
    guint64 seen = 0;
    int i;

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    if (!GTK_IS_ACTIVATABLE(item))
        return NULL;

    action = gtk_activatable_get_related_action(GTK_ACTIVATABLE(item));
    if (action == NULL)
        return NULL;

    name = gtk_action_get_name(action);
    G_GNUC_END_IGNORE_DEPRECATIONS
    if (name == NULL || !g_str_has_prefix(name, "dynamic"))
        return NULL;
    if (!g_ascii_string_to_unsigned(name + strlen("dynamic"), 10,
                                    0, G_MAXUINT64, &index, NULL))
        return NULL;

    path = g_build_filename(g_get_user_config_dir(), "gtk-3.0", "bookmarks", NULL);
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        g_free(path);
        return g_strdup("");   /* a bookmark entry, location unknown */
    }
    g_free(path);

    lines = g_strsplit(contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        char *line = g_strstrip(lines[i]);
        char *space, *line_uri, *line_name = NULL;

        if (line[0] == '\0' || line[0] == '#')
            continue;

        /* A line is "<uri> [<name>]"; the URI never contains a space. */
        space = strpbrk(line, " \t");
        line_uri = g_strdup(line);
        if (space != NULL) {
            line_uri[space - line] = '\0';
            line_name = g_strstrip(space + 1);
        }

        if (seen == index)
            uri = g_strdup(line_uri);
        if (by_name == NULL && label != NULL && line_name != NULL &&
            g_strcmp0(line_name, label) == 0)
            by_name = g_strdup(line_uri);

        seen++;
        g_free(line_uri);
        if (uri != NULL && by_name != NULL)
            break;
    }
    g_strfreev(lines);
    g_free(contents);

    if (uri == NULL)
        return by_name != NULL ? by_name : g_strdup("");

    g_free(by_name);
    return uri;
}

/*
 * desktop_location_uri:
 * The location of one of the places in the Nemo desktop's Go menu.
 *
 * Nemo's desktop application cannot create a window, so its own handler for
 * these entries does nothing: the entry is opened in a real Nemo window from
 * the module instead, like the bookmarks above.  The actions are identified by
 * the names Nemo gives them, which do not change with the language.
 */
static const char *related_action_name(GtkMenuItem *item)
{
    GtkAction *action;
    const char *name = NULL;

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    if (GTK_IS_ACTIVATABLE(item)) {
        action = gtk_activatable_get_related_action(GTK_ACTIVATABLE(item));
        if (action != NULL)
            name = gtk_action_get_name(action);
    }
    G_GNUC_END_IGNORE_DEPRECATIONS

    return name;
}

static char *desktop_location_uri(GtkMenuItem *item)
{
    const char *name = related_action_name(item);
    char *uri;

    if (g_strcmp0(name, "Home") == 0) {
        uri = g_filename_to_uri(g_get_home_dir(), NULL, NULL);
        return uri != NULL ? uri : g_strdup("");
    }
    if (g_strcmp0(name, "Go to Computer") == 0)
        return g_strdup("computer:///");
    if (g_strcmp0(name, "Go to Templates") == 0) {
        const char *special = g_get_user_special_dir(G_USER_DIRECTORY_TEMPLATES);
        char *path = special != NULL
            ? g_strdup(special)
            : g_build_filename(g_get_home_dir(), "Templates", NULL);

        uri = g_filename_to_uri(path, NULL, NULL);
        g_free(path);
        return uri != NULL ? uri : g_strdup("");
    }
    if (g_strcmp0(name, "Go to Trash") == 0)
        return g_strdup("trash:///");
    if (g_strcmp0(name, "Go to Network") == 0)
        return g_strdup("network:///");

    return NULL;
}

/*
 * is_nemo_desktop:
 * Whether this process draws the desktop with Nemo.  Only there do the places
 * of the Go menu need opening in a window of their own.
 */
static gboolean is_nemo_desktop(void)
{
    const char *name = g_get_prgname();

    return name != NULL && g_str_has_prefix(name, "nemo-desktop");
}

/*
 * find_menu_image:
 * The GtkImage a menu item draws, if any: GtkImageMenuItem keeps one as a
 * child, and menu items built by hand put one next to their label.  Submenus
 * are containers of their own and must not be searched.
 */
static GtkWidget *find_menu_image(GtkWidget *widget, int depth)
{
    GList *children, *child;
    GtkWidget *found = NULL;

    if (widget == NULL || depth > 4
        || GTK_IS_MENU(widget) || GTK_IS_MENU_SHELL(widget))
        return NULL;
    if (GTK_IS_IMAGE(widget))
        return widget;
    if (!GTK_IS_CONTAINER(widget))
        return NULL;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL && found == NULL; child = child->next)
        found = find_menu_image(GTK_WIDGET(child->data), depth + 1);
    g_list_free(children);
    return found;
}

static GIcon *menu_item_icon(GtkMenuItem *item)
{
    GtkWidget *image = NULL;
    const gchar *name = NULL;
    gchar *stock_id = NULL;
    GtkStockItem stock_item;
    GIcon *icon = NULL;

    /*
     * GtkImageMenuItem keeps its image to itself in GTK 3.24: the image is not
     * a child of the item and GTK only puts it in the widget tree when it
     * draws the item with menu images enabled.  Reading it through the item is
     * the only way to get the icon of a menu that was never shown.
     */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    if (GTK_IS_IMAGE_MENU_ITEM(item))
        image = gtk_image_menu_item_get_image(GTK_IMAGE_MENU_ITEM(item));
    G_GNUC_END_IGNORE_DEPRECATIONS

    /* Items built by hand keep a GtkImage among their children instead. */
    if (image == NULL)
        image = find_menu_image(GTK_WIDGET(item), 0);

    if (image == NULL)
        return NULL;

    gtk_image_get_gicon(GTK_IMAGE(image), &icon, NULL);
    if (icon != NULL)
        return g_object_ref(icon);

    gtk_image_get_icon_name(GTK_IMAGE(image), &name, NULL);
    if (name != NULL && name[0] != '\0')
        return g_themed_icon_new(name);

    /*
     * GtkImageMenuItem built from a stock id (the GtkAction menus of Nemo and
     * other GTK3 applications) holds its icon as a stock image, which has no
     * icon name of its own.  A stock id is an icon theme name as well, so it
     * is what the panel has to draw.
     */
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_image_get_stock(GTK_IMAGE(image), &stock_id, NULL);
    G_GNUC_END_IGNORE_DEPRECATIONS
    if (stock_id != NULL && stock_id[0] != '\0') {
        /*
         * Only a real stock item has an icon.  A GtkImageMenuItem with
         * use-stock set takes its label as the stock id, and an application
         * that puts a label there instead of a stock id (Xiphos does) would
         * otherwise publish an icon name that names nothing at all.
         */
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        if (gtk_stock_lookup(stock_id, &stock_item))
            return g_themed_icon_new(stock_id);
        G_GNUC_END_IGNORE_DEPRECATIONS
    }

    return NULL;
}

static void add_menu_item(PageBuilder *builder, GtkMenuItem *item)
{
    GtkWidget *submenu = gtk_menu_item_get_submenu(item);
    GIcon *icon = menu_item_icon(item);
    char *text = menu_item_text(item);

    if (submenu != NULL && builder->depth < MAX_DEPTH) {
        PageBuilder sub;
        GMenu *out = g_menu_new();

        sub.out = out;
        sub.section = g_menu_new();
        sub.stack = NULL;
        sub.page = NULL;
        sub.chain_length = 0;
        sub.depth = builder->depth + 1;
        sub.buttons = builder->buttons;   /* submenu items activate their own items */
        sub.toggles = builder->toggles;
        sub.bookmarks = builder->bookmarks;
        sub.desktop = builder->desktop;

        GMenuItem *entry;

        walk_menu_shell(&sub, submenu, 0);
        flush_section(&sub);
        entry = g_menu_item_new(text != NULL ? text : "", NULL);
        g_menu_item_set_submenu(entry, G_MENU_MODEL(out));
        if (icon != NULL)
            g_menu_item_set_icon(entry, icon);
        g_menu_append_item(builder->section, entry);
        g_object_unref(entry);
        g_object_unref(out);
        g_object_unref(sub.section);
        g_free(text);
        if (icon != NULL)
            g_object_unref(icon);
        return;
    }

    if (text != NULL) {
        GWeakRef *ref = g_new0(GWeakRef, 1);
        char *name = g_strdup_printf("unity.item%u", builder->buttons->len);
        GMenuItem *entry;
        gboolean checkable = GTK_IS_CHECK_MENU_ITEM(item);

        if (builder->bookmarks) {
            char *uri = bookmark_uri_for_item(item, text);

            if (uri == NULL && builder->desktop)
                uri = desktop_location_uri(item);

            if (uri != NULL)
                g_object_set_data_full(G_OBJECT(item), BOOKMARK_URI_KEY, uri, g_free);
        }

        g_weak_ref_init(ref, G_OBJECT(item));
        g_ptr_array_add(builder->buttons, ref);
        g_array_append_val(builder->toggles, checkable);

        entry = g_menu_item_new(text, name);
        g_free(name);
        g_free(text);

        if (icon != NULL)
            g_menu_item_set_icon(entry, icon);

        if (checkable) {
            gboolean active = gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(item));

            g_menu_item_set_attribute_value(entry, "toggle-state",
                                            g_variant_new_int32(active ? 1 : 0));
        }
        if (!gtk_widget_get_sensitive(GTK_WIDGET(item)))
            g_menu_item_set_attribute(entry, "enabled", "b", FALSE);

        g_menu_append_item(builder->section, entry);
        g_object_unref(entry);
    } else {
        g_free(text);
    }

    if (icon != NULL)
        g_object_unref(icon);
}

static void walk_menu_shell(PageBuilder *builder, GtkWidget *shell, int depth)
{
    GList *children, *child;

    if (depth > MAX_DEPTH)
        return;

    children = gtk_container_get_children(GTK_CONTAINER(shell));
    for (child = children; child != NULL; child = child->next) {
        GtkWidget *widget = GTK_WIDGET(child->data);

        /* Hidden entries are not part of the menu the application shows. */
        if (!gtk_widget_get_visible(widget))
            continue;
        if (GTK_IS_SEPARATOR_MENU_ITEM(widget)) {
            flush_section(builder);
            continue;
        }
        if (GTK_IS_MENU_ITEM(widget))
            add_menu_item(builder, GTK_MENU_ITEM(widget));
    }
    g_list_free(children);
}

/* Rebuild the menu behind a GtkMenuButton that shows a GtkMenu popup. */
static GMenu *build_menu_widget(GtkMenu *menu, GPtrArray *buttons, GArray *toggles)
{
    PageBuilder builder;
    GMenu *out = g_menu_new();

    builder.out = out;
    builder.section = g_menu_new();
    builder.stack = NULL;
    builder.page = NULL;
    builder.chain_length = 0;
    builder.depth = 0;
    builder.buttons = buttons;
    builder.toggles = toggles;
    builder.bookmarks = FALSE;
    builder.desktop = FALSE;

    walk_menu_shell(&builder, GTK_WIDGET(menu), 0);
    flush_section(&builder);
    g_object_unref(builder.section);

    return out;
}

static GtkWidget *find_menu_bar(GtkWidget *widget, int depth)
{
    GList *children, *child;
    GtkWidget *found = NULL;

    if (widget == NULL || depth > MAX_DEPTH)
        return NULL;
    if (GTK_IS_MENU_BAR(widget))
        return widget;
    if (!GTK_IS_CONTAINER(widget))
        return NULL;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL && found == NULL; child = child->next)
        found = find_menu_bar(GTK_WIDGET(child->data), depth + 1);
    g_list_free(children);
    return found;
}

/*
 * build_menubar_menu:
 * A real menu bar as a menu model: one entry per menu, with the menu's items as
 * a submenu.  Nemo keeps a full menu bar in its desktop window but never shows
 * it, and appmenu-gtk3-module only exports visible menu bars, so the panel sees
 * nothing for the desktop; this is what gives it the desktop's own menus.
 */
static GMenu *build_menubar_menu(GtkMenuBar *bar, GPtrArray *buttons, GArray *toggles,
                                 gboolean desktop)
{
    GMenu *out = g_menu_new();
    GList *children, *child;

    children = gtk_container_get_children(GTK_CONTAINER(bar));
    for (child = children; child != NULL; child = child->next) {
        GtkWidget *widget = GTK_WIDGET(child->data);
        GtkMenuItem *item;
        GtkWidget *submenu;
        GMenu *menu;
        PageBuilder builder;
        char *text;

        if (!GTK_IS_MENU_ITEM(widget) || GTK_IS_SEPARATOR_MENU_ITEM(widget))
            continue;
        if (!gtk_widget_get_visible(widget))
            continue;

        item = GTK_MENU_ITEM(widget);
        submenu = gtk_menu_item_get_submenu(item);
        if (submenu == NULL)
            continue;

        text = menu_item_text(item);
        if (text == NULL || text[0] == '\0') {
            g_free(text);
            continue;
        }

        menu = g_menu_new();
        builder.out = menu;
        builder.section = g_menu_new();
        builder.stack = NULL;
        builder.page = NULL;
        builder.chain_length = 0;
        builder.depth = 1;
        builder.buttons = buttons;
        builder.toggles = toggles;
        builder.bookmarks = TRUE;
        builder.desktop = desktop;

        walk_menu_shell(&builder, submenu, 0);
        flush_section(&builder);
        g_object_unref(builder.section);

        if (g_menu_model_get_n_items(G_MENU_MODEL(menu)) > 0)
            g_menu_append_submenu(out, text, G_MENU_MODEL(menu));
        g_object_unref(menu);
        g_free(text);
    }
    g_list_free(children);

    return out;
}

/*
 * build_popover_menu:
 * Rebuild the menu a popover shows, submenus included.
 */
static GMenu *build_popover_menu(GtkPopover *popover, GPtrArray *buttons, GArray *toggles)
{
    GtkWidget *stack = find_stack(GTK_WIDGET(popover), 0);
    GtkWidget *page = NULL;
    PageBuilder builder;
    GMenu *menu = g_menu_new();

    if (stack != NULL) {
        page = gtk_stack_get_child_by_name(GTK_STACK(stack), "main");
        if (page == NULL) {
            GList *children = gtk_container_get_children(GTK_CONTAINER(stack));
            if (children != NULL)
                page = GTK_WIDGET(children->data);
            g_list_free(children);
        }
    }
    if (page == NULL)
        page = GTK_WIDGET(popover);

    builder.out = menu;
    builder.section = g_menu_new();
    builder.stack = stack != NULL ? GTK_STACK(stack) : NULL;
    builder.page = page;
    builder.chain_length = 0;
    builder.depth = 0;
    builder.buttons = buttons;
    builder.toggles = toggles;
    builder.bookmarks = FALSE;
    builder.desktop = FALSE;

    walk_items(&builder, page, 0);
    flush_section(&builder);
    g_object_unref(builder.section);

    return menu;
}

static gboolean models_equal(GMenuModel *a, GMenuModel *b, int depth);

static gboolean attribute_equal(GMenuModel *a, int i, GMenuModel *b, int j,
                                const char *name)
{
    GVariant *va = g_menu_model_get_item_attribute_value(a, i, name, NULL);
    GVariant *vb = g_menu_model_get_item_attribute_value(b, j, name, NULL);
    gboolean same;

    same = (va == NULL && vb == NULL)
        || (va != NULL && vb != NULL
            && g_variant_is_of_type(va, g_variant_get_type(vb))
            && g_variant_equal(va, vb));

    if (va != NULL)
        g_variant_unref(va);
    if (vb != NULL)
        g_variant_unref(vb);
    return same;
}

static gboolean link_equal(GMenuModel *a, int i, GMenuModel *b, int j,
                           const char *link, int depth)
{
    GMenuModel *la = g_menu_model_get_item_link(a, i, link);
    GMenuModel *lb = g_menu_model_get_item_link(b, j, link);
    gboolean same;

    same = (la == NULL && lb == NULL)
        || (la != NULL && lb != NULL && models_equal(la, lb, depth + 1));

    if (la != NULL)
        g_object_unref(la);
    if (lb != NULL)
        g_object_unref(lb);
    return same;
}

static gboolean items_equal(GMenuModel *a, int i, GMenuModel *b, int j, int depth)
{
    return attribute_equal(a, i, b, j, "label")
        && attribute_equal(a, i, b, j, "action")
        && attribute_equal(a, i, b, j, "target")
        && attribute_equal(a, i, b, j, "toggle-state")
        && attribute_equal(a, i, b, j, "icon")
        && link_equal(a, i, b, j, G_MENU_LINK_SECTION, depth)
        && link_equal(a, i, b, j, G_MENU_LINK_SUBMENU, depth);
}

/*
 * models_equal:
 * Menus that are only widgets cannot tell us when they change, so they are read
 * again every tick; publishing an identical model anyway would make the applet
 * rebuild (and close) a menu while it is open.
 */
static gboolean models_equal(GMenuModel *a, GMenuModel *b, int depth)
{
    int n, i;

    if (depth > 8)
        return TRUE;

    n = g_menu_model_get_n_items(a);
    if (n != g_menu_model_get_n_items(b))
        return FALSE;

    for (i = 0; i < n; i++) {
        if (!items_equal(a, i, b, i, depth))
            return FALSE;
    }
    return TRUE;
}

/*
 * replace_contents:
 * Copy a freshly built menu into an exported one; changing the exported model
 * is what tells the applet about the new items.
 */
static void replace_contents(GMenu *target, GMenuModel *source)
{
    int n, i;

    g_menu_remove_all(target);
    n = g_menu_model_get_n_items(source);

    for (i = 0; i < n; i++) {
        GMenuModel *section = g_menu_model_get_item_link(source, i, G_MENU_LINK_SECTION);
        GMenuItem *item;

        if (section != NULL) {
            g_menu_append_section(target, NULL, section);
            g_object_unref(section);
            continue;
        }

        item = g_menu_item_new_from_model(source, i);
        g_menu_append_item(target, item);
        g_object_unref(item);
    }
}

/* --------------------------------------------------------------------- */
/* Applications to leave alone                                           */
/* --------------------------------------------------------------------- */

/*
 * The applet's settings can name programs whose menus are not to be shown: a
 * program that only draws a sample menu (a theme previewer, for one) looks
 * exactly like one with a real menu, and taking that menu away would leave the
 * program without the thing it exists for.  The applet keeps the list in
 * "ignored-apps.txt" next to this library; a Flatpak application sees that
 * directory read-only, so the file is found the same way inside a sandbox.
 */

static char *ignored_list_path(void)
{
    static char *path = NULL;
    Dl_info info;

    if (path != NULL)
        return path;

    if (dladdr((void *)ignored_list_path, &info) != 0 && info.dli_fname != NULL) {
        char *dir = g_path_get_dirname(info.dli_fname);

        path = g_build_filename(dir, "ignored-apps.txt", NULL);
        g_free(dir);
    } else {
        path = g_build_filename(g_get_user_data_dir(), "cinnamon-globalmenu",
                                "ignored-apps.txt", NULL);
    }

    return path;
}

/* "Theme Roller" and "theme-roller" both become "themeroller". */
static char *normalize_name(const char *text)
{
    GString *out;
    const char *at;

    if (text == NULL)
        return NULL;

    out = g_string_new(NULL);
    for (at = text; *at != '\0'; at++) {
        unsigned char c = (unsigned char)*at;

        if (g_ascii_isalnum(c))
            g_string_append_c(out, g_ascii_tolower(c));
        else if (c >= 0x80)
            g_string_append_c(out, (char)c);
    }

    return g_string_free(out, FALSE);
}

static gboolean name_in_list(GHashTable *names, const char *text)
{
    char *normalized;
    gboolean found;

    if (names == NULL || text == NULL || *text == '\0')
        return FALSE;

    normalized = normalize_name(text);
    if (normalized == NULL || *normalized == '\0') {
        g_free(normalized);
        return FALSE;
    }

    found = g_hash_table_contains(names, normalized);
    if (!found) {
        /* An application id ("io.github.lainsce.ThemeRoller") is matched by
         * its last part as well. */
        char *stem = g_strdup(text);
        gsize length = strlen(stem);
        char *dot;

        if (length > 8 && g_ascii_strcasecmp(stem + length - 8, ".desktop") == 0)
            stem[length - 8] = '\0';
        dot = strrchr(stem, '.');
        if (dot != NULL && dot[1] != '\0') {
            char *base = normalize_name(dot + 1);

            if (base != NULL && *base != '\0')
                found = g_hash_table_contains(names, base);
            g_free(base);
        }
        g_free(stem);
    }

    g_free(normalized);
    return found;
}

/*
 * cmdline_name_in_list:
 * Whether the program's command line names an ignored program.
 *
 * A wrapper program starts the real one under a name of its own: Theme Roller
 * runs as "python3 /usr/bin/theme-roller", and only the argument says which
 * program this is.
 */
static gboolean cmdline_name_in_list(GHashTable *names)
{
    char *contents = NULL;
    gsize length = 0;
    const char *at;
    gboolean found = FALSE;

    if (!g_file_get_contents("/proc/self/cmdline", &contents, &length, NULL))
        return FALSE;

    for (at = contents; at < contents + length && !found; at += strlen(at) + 1) {
        const char *base = strrchr(at, '/');

        found = name_in_list(names, base != NULL ? base + 1 : at);
    }

    g_free(contents);
    return found;
}

/* Set while this module has turned appmenu-gtk-module off for the program. */
static gboolean appmenu_disabled = FALSE;

/* The list, read again at most once a second. */
static GHashTable *ignored_names(void)
{
    static GHashTable *names = NULL;
    static gint64 read_at = 0;
    char *contents = NULL;

    if (names != NULL && g_get_monotonic_time() - read_at < G_USEC_PER_SEC)
        return names;

    read_at = g_get_monotonic_time();

    if (names != NULL)
        g_hash_table_destroy(names);
    names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (g_file_get_contents(ignored_list_path(), &contents, NULL, NULL)) {
        char **lines = g_strsplit(contents, "\n", -1);
        int i;

        for (i = 0; lines[i] != NULL; i++) {
            char *normalized = normalize_name(lines[i]);

            if (normalized != NULL && *normalized != '\0')
                g_hash_table_add(names, normalized);
            else
                g_free(normalized);
        }
        g_strfreev(lines);
        g_free(contents);
    }

    return names;
}

static gboolean app_is_ignored(void)
{
    GHashTable *names = ignored_names();

    if (g_hash_table_size(names) == 0)
        return FALSE;

    return name_in_list(names, g_get_prgname())
        || name_in_list(names, g_get_application_name())
        || name_in_list(names, gdk_get_program_class())
        || cmdline_name_in_list(names);
}

/*
 * keep_menubars_visible:
 * Take away the shell's claim on the program's menu bars.
 *
 * appmenu-gtk-module hides every GTK3 menu bar of the process while the
 * applet's registrar is on the bus, by setting "gtk-shell-shows-menubar" on the
 * program's settings.  A program the settings leave alone drew its menu bars
 * for its own reasons, so the claim is taken back.  The module normally never
 * loads for such a program (see gtk_module_init); this covers a module that
 * was loaded before this one.
 */
static void keep_menubars_visible(void)
{
    GtkSettings *settings = gtk_settings_get_default();
    gboolean shell_shows = TRUE;

    if (settings == NULL)
        return;

    g_object_get(settings, "gtk-shell-shows-menubar", &shell_shows, NULL);
    if (shell_shows)
        g_object_set(settings, "gtk-shell-shows-menubar", FALSE, NULL);
}

/* Give the menu bars back to the shell once the program is no longer ignored. */
static void hand_menubars_back(void)
{
    GtkSettings *settings = gtk_settings_get_default();
    GVariant *reply;

    if (settings == NULL || session == NULL)
        return;

    reply = g_dbus_connection_call_sync(
        session, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner",
        g_variant_new("(s)", "com.canonical.AppMenu.Registrar"),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);

    if (reply != NULL) {
        gboolean present = FALSE;

        g_variant_get(reply, "(b)", &present);
        g_variant_unref(reply);
        if (present)
            g_object_set(settings, "gtk-shell-shows-menubar", TRUE, NULL);
    }
}

/* --------------------------------------------------------------------- */
/* Picking the primary menu of a window                                   */
/* --------------------------------------------------------------------- */

static void buttons_free(GPtrArray *buttons);

typedef struct {
    GtkMenuButton *button;
    GMenuModel *model;   /* owned, or NULL for widget based menus */
    GMenu *built;        /* owned, or NULL for model based menus */
    GPtrArray *buttons;  /* owned; GWeakRef* to the buttons behind the items */
    GArray *toggles;     /* owned; gboolean per item */
    int score;
    GtkMenu *popup_menu; /* weak; set when the menu is not attached to a button */
} Candidate;

/*
 * Header bar applications are the ones that put their menu in a GtkHeaderBar:
 * any menu button there is a candidate.  Other applications (LibreOffice among
 * them) also have menu buttons — dropdown buttons on a toolbar, the menu of a
 * recent files list — so a button outside a header bar only counts when its
 * menu carries an About/Preferences/Help/Quit style entry, which those menus
 * never do.
 */
#define SECONDARY_SCORE 60
static gboolean in_header_bar(GtkWidget *widget)
{
    GtkWidget *parent = gtk_widget_get_parent(widget);
    int depth = 0;

    while (parent != NULL && depth++ < 32) {
        if (GTK_IS_HEADER_BAR(parent))
            return TRUE;
        parent = gtk_widget_get_parent(parent);
    }

    return FALSE;
}

static void consider_button(GtkMenuButton *button, Candidate *best)
{
    GMenuModel *model;
    GMenu *built;
    GPtrArray *buttons = NULL;
    GArray *toggles = NULL;
    GtkPopover *popover;
    int score;
    int required = in_header_bar(GTK_WIDGET(button)) ? MIN_SCORE : SECONDARY_SCORE;

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    model = gtk_menu_button_get_menu_model(button);
    G_GNUC_END_IGNORE_DEPRECATIONS
    built = NULL;

    if (model != NULL) {
        g_object_ref(model);
        score = model_score(model, 0);
        if (score < required) {
            g_object_unref(model);
            return;
        }
    } else {
        popover = gtk_menu_button_get_popover(button);
        buttons = g_ptr_array_new();
        toggles = g_array_new(FALSE, FALSE, sizeof(gboolean));
        if (popover != NULL) {
            built = build_popover_menu(popover, buttons, toggles);
        } else {
            GtkMenu *popup = gtk_menu_button_get_popup(button);

            if (popup == NULL) {
                buttons_free(buttons);
                g_array_free(toggles, TRUE);
                return;
            }
            built = build_menu_widget(popup, buttons, toggles);
        }
        score = model_score(G_MENU_MODEL(built), 0);
        if (score < required) {
            g_object_unref(built);
            buttons_free(buttons);
            g_array_free(toggles, TRUE);
            return;
        }
    }

    if (score > best->score) {
        if (best->model != NULL)
            g_object_unref(best->model);
        if (best->built != NULL)
            g_object_unref(best->built);
        if (best->buttons != NULL)
            buttons_free(best->buttons);
        if (best->toggles != NULL)
            g_array_free(best->toggles, TRUE);
        best->button = button;
        best->model = model;
        best->built = built;
        best->buttons = buttons;
        best->toggles = toggles;
        best->score = score;
        return;
    }

    if (model != NULL)
        g_object_unref(model);
    if (built != NULL)
        g_object_unref(built);
    if (buttons != NULL)
        buttons_free(buttons);
    if (toggles != NULL)
        g_array_free(toggles, TRUE);
}

static void find_candidate(GtkWidget *widget, Candidate *best, int depth)
{
    GList *children, *child;

    if (widget == NULL || depth > MAX_DEPTH)
        return;

    if (GTK_IS_MENU_BUTTON(widget)) {
        consider_button(GTK_MENU_BUTTON(widget), best);
        return;
    }

    if (!GTK_IS_CONTAINER(widget))
        return;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL; child = child->next)
        find_candidate(GTK_WIDGET(child->data), best, depth + 1);
    g_list_free(children);
}

/* --------------------------------------------------------------------- */
/* Registry                                                              */
/* --------------------------------------------------------------------- */

/*
 * The menu of a header bar button is shown in the panel, so the button is
 * hidden while the panel has it: the application shows one menu instead of two.
 * That only happens while the applet really has the menu; if the applet is not
 * running the button comes back, so an application is never left without a way
 * to reach its own menu.  This is the same thing LibreOffice does with its menu
 * bar once something else owns the menu.
 */
static void hide_source_button(WindowOptions *options)
{
    if (options->button == NULL)
        return;
    if (gtk_widget_get_visible(GTK_WIDGET(options->button))) {
        gtk_widget_hide(GTK_WIDGET(options->button));
        options->button_hidden = TRUE;
    }
}

static void restore_source_button(WindowOptions *options)
{
    if (options->button == NULL || !options->button_hidden)
        return;
    gtk_widget_show(GTK_WIDGET(options->button));
    options->button_hidden = FALSE;
}

static void on_register_done(GObject *source, GAsyncResult *result, gpointer data)
{
    WindowOptions *options = data;
    GError *error = NULL;
    GVariant *reply;

    options->registering = FALSE;

    reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply != NULL) {
        options->registered = TRUE;
        g_variant_unref(reply);
        hide_source_button(options);
        return;
    }

    if (error != NULL) {
        /* No applet on the bus: the menu is not shown anywhere, so the button
         * has to come back. */
        if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
            g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
            restore_source_button(options);
        g_error_free(error);
    }
}

static void register_options(WindowOptions *options)
{
    if (options->registered || options->registering || session == NULL)
        return;

    /* The applet may not be running (yet): retry, but not on every tick. */
    if (options->attempts > 0 && options->attempts % 5 != 0) {
        options->attempts++;
        return;
    }
    options->attempts++;

    options->registering = TRUE;
    g_dbus_connection_call(
        session, OPTIONS_SERVICE, OPTIONS_OBJECT, OPTIONS_IFACE, "RegisterOptions",
        g_variant_new("(uso)", options->xid,
                      g_dbus_connection_get_unique_name(session), options->path),
        NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, on_register_done, options);
}

static void unregister_options(WindowOptions *options)
{
    if (!options->registered || session == NULL)
        return;

    restore_source_button(options);
    options->registered = FALSE;
    g_dbus_connection_call(
        session, OPTIONS_SERVICE, OPTIONS_OBJECT, OPTIONS_IFACE, "UnregisterOptions",
        g_variant_new("(u)", options->xid), NULL, G_DBUS_CALL_FLAGS_NONE, 1000,
        NULL, NULL, NULL);
}

/* --------------------------------------------------------------------- */
/* Per-window state                                                      */
/* --------------------------------------------------------------------- */

/*
 * The registry lives in the applet, which is reloaded whenever the applet is
 * updated.  A new instance starts with an empty map, so every window has to
 * register again when the name changes hands.
 */
static void on_registry_owner_changed(GDBusConnection *conn, const char *sender,
                                     const char *path, const char *iface,
                                     const char *signal, GVariant *params, gpointer data)
{
    GList *windows, *entry;

    (void)conn;
    (void)sender;
    (void)path;
    (void)iface;
    (void)signal;
    (void)data;

    if (params != NULL) {
        const char *name = NULL;
        const char *old_owner = NULL;
        const char *new_owner = NULL;

        g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
        applet_present = new_owner != NULL && new_owner[0] != '\0';
    }

    windows = gtk_window_list_toplevels();
    for (entry = windows; entry != NULL; entry = entry->next) {
        WindowOptions *options = g_object_get_data(G_OBJECT(entry->data), DATA_KEY);

        if (options == NULL)
            continue;
        options->registered = FALSE;
        options->attempts = 0;
        if (!applet_present) {
            /* Nothing shows the menu any more: give the button back. */
            restore_source_button(options);
            continue;
        }
        register_options(options);
    }
    g_list_free(windows);
}

/**
 * Menus that exist only as widgets
 *
 * GTK builds these from a GMenuModel with an internal tracker and leaves no
 * action name on the buttons, so the items of such a menu are exported with
 * actions of our own ("unity.item<n>") that press the button they came from.
 * That runs whatever the item does in the application - plain actions, stateful
 * ones such as Fullscreen, and submenu entries alike.
 */

static void on_item_activate(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    GWeakRef *ref = data;
    GObject *widget = g_weak_ref_get(ref);

    (void)action;
    (void)parameter;

    if (widget != NULL) {
        const char *bookmark = GTK_IS_MENU_ITEM(widget)
            ? g_object_get_data(widget, BOOKMARK_URI_KEY) : NULL;

        if (bookmark != NULL) {
            /* Nemo's desktop application cannot create a window, so its own
             * bookmark handler asserts and takes the desktop down.  A bookmark
             * means "show this location in Nemo", which is what running Nemo on
             * the location does.  An entry whose location was not found stays
             * inert rather than reaching that handler. */
            if (bookmark[0] != '\0') {
                char *argv[] = { (char *)"nemo", (char *)bookmark, NULL };

                g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
                              NULL, NULL, NULL, NULL);
            }
        }
        /* GTK's menu tracker listens for "clicked", which activating a widget
         * does not emit for buttons. */
        else if (GTK_IS_MENU_ITEM(widget))
            gtk_menu_item_activate(GTK_MENU_ITEM(widget));
        else if (GTK_IS_BUTTON(widget))
            gtk_button_clicked(GTK_BUTTON(widget));
        else if (GTK_IS_WIDGET(widget))
            gtk_widget_activate(GTK_WIDGET(widget));
        g_object_unref(widget);
    }
}

static void buttons_clear(GPtrArray *buttons)
{
    guint i;

    if (buttons == NULL)
        return;

    for (i = 0; i < buttons->len; i++) {
        GWeakRef *ref = g_ptr_array_index(buttons, i);

        g_weak_ref_clear(ref);
        g_free(ref);
    }
    g_ptr_array_set_size(buttons, 0);
}

static void buttons_free(GPtrArray *buttons)
{
    if (buttons == NULL)
        return;
    buttons_clear(buttons);
    g_ptr_array_free(buttons, TRUE);
}

static gboolean buttons_same(GPtrArray *a, GPtrArray *b)
{
    guint i;

    if (a == NULL || b == NULL || a->len != b->len)
        return FALSE;

    for (i = 0; i < a->len; i++) {
        GObject *oa = g_weak_ref_get(g_ptr_array_index(a, i));
        GObject *ob = g_weak_ref_get(g_ptr_array_index(b, i));
        gboolean same = (oa == ob);

        if (oa != NULL)
            g_object_unref(oa);
        if (ob != NULL)
            g_object_unref(ob);
        if (!same)
            return FALSE;
    }
    return TRUE;
}

static void drop_actions(WindowOptions *options)
{
    if (options->actions_export_id != 0 && session != NULL) {
        g_dbus_connection_unexport_action_group(session, options->actions_export_id);
        options->actions_export_id = 0;
    }
    if (options->actions != NULL) {
        g_object_unref(options->actions);
        options->actions = NULL;
    }
    if (options->buttons != NULL)
        buttons_clear(options->buttons);
    if (options->toggles != NULL)
        g_array_set_size(options->toggles, 0);
}

/* Takes ownership of @buttons and @toggles: they move to the window. */
static void rebuild_actions(WindowOptions *options, GPtrArray *buttons, GArray *toggles)
{
    GError *error = NULL;
    guint i;

    drop_actions(options);

    if (options->buttons == NULL)
        options->buttons = g_ptr_array_new();
    if (options->toggles == NULL)
        options->toggles = g_array_new(FALSE, FALSE, sizeof(gboolean));

    options->actions = g_simple_action_group_new();

    for (i = 0; i < buttons->len; i++) {
        GWeakRef *ref = g_ptr_array_index(buttons, i);
        gboolean is_toggle = i < toggles->len
            ? g_array_index(toggles, gboolean, i) : FALSE;
        GSimpleAction *action;
        char name[32];

        g_snprintf(name, sizeof name, "item%u", i);
        /* A checked item is activated with the state to move to; the parameter
         * is not used, the button decides what it means. */
        action = g_simple_action_new(name, is_toggle ? G_VARIANT_TYPE_BOOLEAN : NULL);
        g_signal_connect_data(action, "activate", G_CALLBACK(on_item_activate),
                              ref, NULL, 0);
        g_action_map_add_action(G_ACTION_MAP(options->actions), G_ACTION(action));
        g_object_unref(action);

        g_ptr_array_add(options->buttons, ref);
        g_array_append_val(options->toggles, is_toggle);
    }

    g_ptr_array_set_free_func(buttons, NULL);
    g_ptr_array_free(buttons, TRUE);
    g_array_free(toggles, TRUE);

    options->actions_export_id = g_dbus_connection_export_action_group(
        session, options->path, G_ACTION_GROUP(options->actions), &error);
    if (error != NULL)
        g_error_free(error);
}

static void free_options(WindowOptions *options)
{
    /* The weak pointer points into @options, which is about to go away. */
    if (options->button != NULL) {
        restore_source_button(options);
        g_object_remove_weak_pointer(G_OBJECT(options->button),
                                     (gpointer *)&options->button);
        options->button = NULL;
    }
    if (options->popup_menu != NULL) {
        g_object_remove_weak_pointer(G_OBJECT(options->popup_menu),
                                     (gpointer *)&options->popup_menu);
        options->popup_menu = NULL;
    }

    drop_actions(options);
    if (options->buttons != NULL) {
        g_ptr_array_free(options->buttons, TRUE);
        options->buttons = NULL;
    }
    if (options->toggles != NULL) {
        g_array_free(options->toggles, TRUE);
        options->toggles = NULL;
    }

    if (options->export_id != 0 && session != NULL && options->path != NULL) {
        g_dbus_connection_unexport_menu_model(session, options->export_id);
        options->export_id = 0;
    }
    unregister_options(options);
    if (options->wrapper != NULL)
        g_object_unref(options->wrapper);
    if (options->built != NULL)
        g_object_unref(options->built);
    if (options->source != NULL)
        g_object_unref(options->source);
    g_free(options->path);
    g_free(options);
}

static void on_window_destroyed(gpointer data)
{
    free_options((WindowOptions *)data);
}

/*
 * model_action:
 * The action a menu item of a model runs: "app." actions live on the
 * GtkApplication, "win." actions and plain names on the window.
 */
static GAction *model_action(GtkWidget *window, const char *name)
{
    GtkApplication *app;

    if (window == NULL || name == NULL || name[0] == '\0')
        return NULL;

    if (g_str_has_prefix(name, "app.")) {
        app = gtk_window_get_application(GTK_WINDOW(window));
        if (app != NULL && G_IS_ACTION_MAP(app))
            return g_action_map_lookup_action(G_ACTION_MAP(app), name + 4);
        return NULL;
    }

    if (g_str_has_prefix(name, "win.") && G_IS_ACTION_MAP(window))
        return g_action_map_lookup_action(G_ACTION_MAP(window), name + 4);

    if (G_IS_ACTION_MAP(window)) {
        GAction *action = g_action_map_lookup_action(G_ACTION_MAP(window), name);

        if (action != NULL)
            return action;
    }

    app = gtk_window_get_application(GTK_WINDOW(window));
    if (app != NULL && G_IS_ACTION_MAP(app))
        return g_action_map_lookup_action(G_ACTION_MAP(app), name);
    return NULL;
}

/*
 * action_toggle_state:
 * Whether an item shows a check, and whether it is checked.
 *
 * A boolean action state is a check entry.  An action with a target of its
 * state's type is one entry of a radio group: the one whose target the state
 * equals is the checked one.  This is what GTK itself draws from the model.
 */
static gboolean action_toggle_state(GAction *action, GVariant *target,
                                    gboolean *checked)
{
    GVariant *state;

    *checked = FALSE;
    if (action == NULL)
        return FALSE;

    state = g_action_get_state(action);
    if (state == NULL)
        return FALSE;

    if (g_variant_is_of_type(state, G_VARIANT_TYPE_BOOLEAN)) {
        *checked = g_variant_get_boolean(state);
        g_variant_unref(state);
        return TRUE;
    }

    if (target != NULL && g_variant_is_of_type(target, g_variant_get_type(state))) {
        *checked = g_variant_equal(state, target);
        g_variant_unref(state);
        return TRUE;
    }

    g_variant_unref(state);
    return FALSE;
}

static GMenu *build_model_menu(GMenuModel *model, GtkWidget *window, int depth);

/*
 * append_model_items:
 * Copy the items of @model into @out, with the check states of their actions.
 * Sections and submenus are copied the same way; nothing of the application's
 * own model is changed.
 */
static void append_model_items(GMenu *out, GMenuModel *model, GtkWidget *window,
                               int depth)
{
    int n, i;

    if (model == NULL || depth > 8)
        return;

    n = g_menu_model_get_n_items(model);
    for (i = 0; i < n; i++) {
        GMenuModel *link = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);

        if (link != NULL) {
            GMenu *section = build_model_menu(link, window, depth + 1);

            if (g_menu_model_get_n_items(G_MENU_MODEL(section)) > 0)
                g_menu_append_section(out, NULL, G_MENU_MODEL(section));
            g_object_unref(section);
            g_object_unref(link);
            continue;
        }

        {
            GMenuItem *item = g_menu_item_new_from_model(model, i);
            GMenuModel *submenu = g_menu_model_get_item_link(model, i,
                                                             G_MENU_LINK_SUBMENU);
            GVariant *value, *target;
            char *name = NULL;
            GAction *action;
            gboolean checked = FALSE;

            if (submenu != NULL) {
                GMenu *sub = build_model_menu(submenu, window, depth + 1);

                g_menu_item_set_submenu(item, G_MENU_MODEL(sub));
                g_object_unref(sub);
                g_object_unref(submenu);
            }

            value = g_menu_model_get_item_attribute_value(
                model, i, G_MENU_ATTRIBUTE_ACTION, G_VARIANT_TYPE_STRING);
            if (value != NULL) {
                name = g_variant_dup_string(value, NULL);
                g_variant_unref(value);
            }
            target = g_menu_model_get_item_attribute_value(
                model, i, G_MENU_ATTRIBUTE_TARGET, NULL);

            action = model_action(window, name);
            if (action_toggle_state(action, target, &checked)) {
                g_menu_item_set_attribute_value(item, "toggle-state",
                                                g_variant_new_int32(checked ? 1 : 0));
            }

            if (target != NULL)
                g_variant_unref(target);
            g_free(name);
            g_menu_append_item(out, item);
            g_object_unref(item);
        }
    }
}

static GMenu *build_model_menu(GMenuModel *model, GtkWidget *window, int depth)
{
    GMenu *out = g_menu_new();

    append_model_items(out, model, window, depth);
    return out;
}

static void adopt_candidate(WindowOptions *options, Candidate *candidate)
{
    GMenuModel *menu;

    if (options->source != NULL) {
        g_object_unref(options->source);
        options->source = NULL;
    }
    if (options->built != NULL) {
        g_object_unref(options->built);
        options->built = NULL;
    }

    /* The button can go away while its window stays (rebuilt header bars,
     * changed window contents), so it has to be a weak pointer. */
    if (options->button != NULL) {
        restore_source_button(options);
        g_object_remove_weak_pointer(G_OBJECT(options->button),
                                     (gpointer *)&options->button);
    }
    options->button = candidate->button;
    options->button_hidden = FALSE;
    if (options->button != NULL) {
        g_object_add_weak_pointer(G_OBJECT(options->button),
                                  (gpointer *)&options->button);
        if (options->registered)
            hide_source_button(options);
    }

    if (options->popup_menu != NULL) {
        g_object_remove_weak_pointer(G_OBJECT(options->popup_menu),
                                     (gpointer *)&options->popup_menu);
        options->popup_menu = NULL;
    }
    options->popup_menu = candidate->popup_menu;
    options->self_shown = candidate->popup_menu != NULL;
    if (options->popup_menu != NULL)
        g_object_add_weak_pointer(G_OBJECT(options->popup_menu),
                                  (gpointer *)&options->popup_menu);

    if (candidate->model != NULL) {
        drop_actions(options);
        options->source = candidate->model;   /* takes the reference */
        options->widget_based = FALSE;
        /* A GMenuModel carries no check state: an item whose action holds a
         * state (Mines' "Use Question Flags") is drawn as a check entry by
         * GTK from the action, so the state is copied into the exported menu
         * here.  Action names stay as they are, so activating an item still
         * runs the application's own action. */
        options->built = build_model_menu(candidate->model,
                                          GTK_WIDGET(options->window), 0);
        menu = G_MENU_MODEL(options->built);
    } else {
        options->built = candidate->built;    /* takes the reference */
        options->widget_based = TRUE;
        menu = G_MENU_MODEL(candidate->built);
        rebuild_actions(options, candidate->buttons, candidate->toggles);
        candidate->buttons = NULL;
        candidate->toggles = NULL;
    }

    g_menu_remove_all(options->wrapper);
    g_menu_append_submenu(options->wrapper, "Options", menu);
}

/* Allocate the per-window state and export an empty menu; the caller fills it. */
static WindowOptions *allocate_options(GtkWindow *window)
{
    WindowOptions *options;
    GError *error = NULL;
    GdkWindow *gdk_window;

    gdk_window = gtk_widget_get_window(GTK_WIDGET(window));
    if (gdk_window == NULL)
        return NULL;

    options = g_new0(WindowOptions, 1);
    options->window = window;
    options->xid = gdk_x11_window_get_xid(gdk_window);
    options->wrapper = g_menu_new();
    options->path = g_strdup_printf(EXPORT_PREFIX "%u", next_window_id++);

    options->export_id = g_dbus_connection_export_menu_model(
        session, options->path, G_MENU_MODEL(options->wrapper), &error);
    if (error != NULL) {
        g_error_free(error);
        g_free(options->path);
        g_object_unref(options->wrapper);
        g_free(options);
        return NULL;
    }

    g_object_set_data_full(G_OBJECT(window), DATA_KEY, options, on_window_destroyed);
    return options;
}

/*
 * create_menubar_options:
 * Export a real menu bar as the window's menu, one entry per menu.  There is no
 * button to hide: the menu bar is not part of the window's visible interface.
 */
static WindowOptions *create_menubar_options(GtkWindow *window, GtkMenuBar *bar)
{
    WindowOptions *options;
    GPtrArray *buttons;
    GArray *toggles;

    options = allocate_options(window);
    if (options == NULL)
        return NULL;

    GMenu *menu;

    buttons = g_ptr_array_new();
    toggles = g_array_new(FALSE, FALSE, sizeof(gboolean));
    options->menubar_based = TRUE;
    options->widget_based = TRUE;

    /*
     * The exported menu itself is the one refresh_options() keeps up to date.
     * A copy of the first menu would freeze every later change: the panel keeps
     * the action names it read at start-up while the actions are re-registered
     * for the new menu, so clicking an entry would run the entry of another row.
     */
    menu = build_menubar_menu(bar, buttons, toggles, is_nemo_desktop());
    options->built = g_object_ref(options->wrapper);
    replace_contents(options->built, G_MENU_MODEL(menu));
    g_object_unref(menu);

    /* Takes ownership of both arrays: the items point at their menu items. */
    rebuild_actions(options, buttons, toggles);
    return options;
}

/*
 * menu_bar_opted_out:
 * Whether the application asked the menu proxy to leave its menu bar alone.
 * AisleRiot sets UBUNTU_MENUPROXY itself for exactly that, which is why its
 * menu bar stays in its window; exporting that bar here as well would show the
 * same menus twice.  This is the variable appmenu-gtk3-module checks too.
 */
static gboolean
menu_bar_opted_out(void)
{
    /* The variable this module sets for an ignored program is not the
     * application's own choice, so it does not count here. */
    if (appmenu_disabled)
        return FALSE;

    return g_getenv("UBUNTU_MENUPROXY") != NULL;
}

static WindowOptions *create_options(GtkWindow *window)
{
    Candidate best = { NULL, NULL, NULL, NULL, NULL, 0, NULL };
    WindowOptions *options;
    GtkWidget *bar;

    find_candidate(GTK_WIDGET(window), &best, 0);
    if (best.button == NULL || best.score < MIN_SCORE) {
        if (best.model != NULL)
            g_object_unref(best.model);
        if (best.built != NULL)
            g_object_unref(best.built);
        if (best.buttons != NULL)
            buttons_free(best.buttons);
        if (best.toggles != NULL)
            g_array_free(best.toggles, TRUE);

        /*
         * A window with a real menu bar keeps its menus in GtkMenu widgets.
         * Nemo draws the desktop from one (with the bar hidden), and older
         * applications show it; either way those are the window's menus and
         * exporting them from the widgets keeps the icons of their items,
         * which the menu bar appmenu-gtk3-module exports does not have.
         */
        bar = find_menu_bar(GTK_WIDGET(window), 0);
        if (bar != NULL && !menu_bar_opted_out())
            return create_menubar_options(window, GTK_MENU_BAR(bar));
        return NULL;
    }

    options = allocate_options(window);
    if (options == NULL) {
        if (best.model != NULL)
            g_object_unref(best.model);
        if (best.built != NULL)
            g_object_unref(best.built);
        if (best.buttons != NULL)
            buttons_free(best.buttons);
        if (best.toggles != NULL)
            g_array_free(best.toggles, TRUE);
        return NULL;
    }

    adopt_candidate(options, &best);
    return options;
}

static void refresh_options(WindowOptions *options)
{
    /* A menu read from a menu bar is re-read every tick, like the menus built
     * from widgets: an item can appear, disappear or be toggled while the panel
     * shows the menu. */
    if (options->menubar_based) {
        GtkWidget *bar = find_menu_bar(GTK_WIDGET(options->window), 0);
        GPtrArray *buttons = g_ptr_array_new();
        GArray *toggles = g_array_new(FALSE, FALSE, sizeof(gboolean));
        GMenu *fresh;

        if (bar == NULL) {
            buttons_free(buttons);
            g_array_free(toggles, TRUE);
            g_object_set_data(G_OBJECT(options->window), DATA_KEY, NULL);
            return;
        }

        fresh = build_menubar_menu(GTK_MENU_BAR(bar), buttons, toggles, is_nemo_desktop());
        if (!models_equal(G_MENU_MODEL(options->built), G_MENU_MODEL(fresh), 0))
            replace_contents(options->built, G_MENU_MODEL(fresh));
        g_object_unref(fresh);

        if (buttons_same(options->buttons, buttons)) {
            buttons_free(buttons);
            g_array_free(toggles, TRUE);
        } else {
            rebuild_actions(options, buttons, toggles);
        }
        return;
    }

    /* A menu the application pops up itself is re-read from that menu. */
    if (options->self_shown) {
        GPtrArray *buttons;
        GArray *toggles;
        GMenu *fresh;

        if (options->popup_menu == NULL) {
            /* The menu is gone: let the window be looked at again. */
            g_object_set_data(G_OBJECT(options->window), DATA_KEY, NULL);
            return;
        }

        buttons = g_ptr_array_new();
        toggles = g_array_new(FALSE, FALSE, sizeof(gboolean));
        fresh = build_menu_widget(options->popup_menu, buttons, toggles);
        if (!models_equal(G_MENU_MODEL(options->built), G_MENU_MODEL(fresh), 0))
            replace_contents(options->built, G_MENU_MODEL(fresh));
        g_object_unref(fresh);

        if (buttons_same(options->buttons, buttons)) {
            buttons_free(buttons);
            g_array_free(toggles, TRUE);
        } else {
            rebuild_actions(options, buttons, toggles);
        }
        return;
    }

    /* The menu button was destroyed with the contents of its window: drop what
     * we exported for it and let the window be looked at again.  Using the
     * freed widget here is what crashed applications. */
    if (options->button == NULL) {
        g_object_set_data(G_OBJECT(options->window), DATA_KEY, NULL);
        return;
    }

    /* Menus built from widgets cannot notify us of a change, so they are read
     * again on every tick; the exported model reports the difference itself. */
    if (options->widget_based && options->built != NULL) {
        GtkPopover *popover = gtk_menu_button_get_popover(options->button);
        GPtrArray *buttons = g_ptr_array_new();
        GArray *toggles = g_array_new(FALSE, FALSE, sizeof(gboolean));
        GMenu *fresh;

        if (popover != NULL) {
            fresh = build_popover_menu(popover, buttons, toggles);
        } else {
            GtkMenu *popup = gtk_menu_button_get_popup(options->button);

            if (popup == NULL) {
                buttons_free(buttons);
                g_array_free(toggles, TRUE);
                return;
            }
            fresh = build_menu_widget(popup, buttons, toggles);
        }
        if (!models_equal(G_MENU_MODEL(options->built), G_MENU_MODEL(fresh), 0))
            replace_contents(options->built, G_MENU_MODEL(fresh));
        g_object_unref(fresh);

        /* The buttons may have been recreated with the same contents. */
        if (buttons_same(options->buttons, buttons)) {
            buttons_free(buttons);
            g_array_free(toggles, TRUE);
        } else {
            rebuild_actions(options, buttons, toggles);
        }
        return;
    }

    /* A model based button can be pointed at a different model later on. */
    {
        GMenuModel *current;

        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        current = gtk_menu_button_get_menu_model(options->button);
        G_GNUC_END_IGNORE_DEPRECATIONS
        if (current != options->source) {
            if (current != NULL) {
                Candidate candidate = { options->button, current, NULL, NULL, NULL, 0, NULL };
                g_object_ref(current);
                adopt_candidate(options, &candidate);
            }
            return;
        }

        /* The model itself does not change when an action is toggled: its state
         * lives in the action, so the copy is read again to follow it. */
        if (options->source != NULL && options->built != NULL) {
            GMenu *fresh = build_model_menu(options->source,
                                            GTK_WIDGET(options->window), 0);

            if (!models_equal(G_MENU_MODEL(options->built), G_MENU_MODEL(fresh), 0))
                replace_contents(options->built, G_MENU_MODEL(fresh));
            g_object_unref(fresh);
        }
    }
}

/* --------------------------------------------------------------------- */
/* Menus the application pops up itself                                  */
/* --------------------------------------------------------------------- */

/*
 * Software Manager (mintinstall) builds its header bar menu as a GtkMenu and
 * opens it from the button's "clicked" handler with gtk_menu_popup_at_pointer()
 * rather than handing the menu to the button.  Such a menu is in no widget
 * tree, so the scan above never finds it; it is caught as it is shown, exported
 * in place of the popup, and the button goes away as it does for every other
 * application whose menu the panel shows.
 */

/* The header bar menu button that opens a menu of its own. */
static GtkMenuButton *find_manual_button(GtkWidget *widget, int depth);

/* The window the popup belongs to: the one whose button was clicked is the
 * active window, and a popup can only belong to a window of this process. */
static GtkWindow *popup_target_window(void)
{
    GList *windows = gtk_window_list_toplevels();
    GList *entry;
    GtkWindow *active = NULL;
    GtkWindow *only = NULL;
    int count = 0;

    for (entry = windows; entry != NULL; entry = entry->next) {
        GtkWindow *window = GTK_WINDOW(entry->data);

        if (!gtk_widget_get_visible(GTK_WIDGET(window))
            || gtk_window_get_window_type(window) == GTK_WINDOW_POPUP)
            continue;
        if (find_manual_button(GTK_WIDGET(window), 0) == NULL)
            continue;

        count++;
        only = window;
        if (gtk_window_is_active(window))
            active = window;
    }
    g_list_free(windows);

    if (active != NULL)
        return active;
    if (count == 1)
        return only;

    return NULL;
}

/* The header bar menu button that opens a menu of its own. */
static GtkMenuButton *find_manual_button(GtkWidget *widget, int depth)
{
    GList *children, *child;
    GtkMenuButton *found = NULL;

    if (widget == NULL || depth > MAX_DEPTH)
        return NULL;

    if (GTK_IS_MENU_BUTTON(widget) && in_header_bar(widget)) {
        GtkMenuButton *button = GTK_MENU_BUTTON(widget);
        GMenuModel *model;

        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        model = gtk_menu_button_get_menu_model(button);
        G_GNUC_END_IGNORE_DEPRECATIONS

        if (model == NULL
            && gtk_menu_button_get_popover(button) == NULL
            && gtk_menu_button_get_popup(button) == NULL)
            return button;
    }

    if (!GTK_IS_CONTAINER(widget))
        return NULL;

    children = gtk_container_get_children(GTK_CONTAINER(widget));
    for (child = children; child != NULL && found == NULL; child = child->next)
        found = find_manual_button(GTK_WIDGET(child->data), depth + 1);
    g_list_free(children);
    return found;
}

static gboolean pop_down_menu(gpointer data)
{
    GtkMenu *menu = GTK_MENU(data);

    if (gtk_widget_get_visible(GTK_WIDGET(menu)))
        gtk_menu_popdown(menu);

    return G_SOURCE_REMOVE;
}

static gboolean take_over_menu(GtkMenu *menu)
{
    GtkWindow *window;
    GtkMenuButton *button;
    WindowOptions *options;
    GPtrArray *buttons;
    GArray *toggles;
    GMenu *built;
    Candidate candidate;
    int score;

    /* A program the settings leave alone shows its own menus. */
    if (app_is_ignored())
        return FALSE;

    /* A menu the button owns is read from the button, below. */
    if (gtk_menu_get_attach_widget(menu) != NULL)
        return FALSE;

    /* Nowhere to put the menu: let the application show it as it always did. */
    if (!applet_present)
        return FALSE;

    window = popup_target_window();
    if (window == NULL)
        return FALSE;

    options = g_object_get_data(G_OBJECT(window), DATA_KEY);
    if (options != NULL && options->source != NULL && !options->self_shown)
        return FALSE;   /* the window's menu is already known */

    button = find_manual_button(GTK_WIDGET(window), 0);
    if (button == NULL)
        return FALSE;

    buttons = g_ptr_array_new();
    toggles = g_array_new(FALSE, FALSE, sizeof(gboolean));
    built = build_menu_widget(menu, buttons, toggles);
    score = model_score(G_MENU_MODEL(built), 0);

    /* Only the primary menu of the header bar is taken over: a context menu
     * without About/Preferences/Quit style entries stays the application's. */
    if (score < MIN_SCORE + 50) {
        g_object_unref(built);
        buttons_free(buttons);
        g_array_free(toggles, TRUE);
        return FALSE;
    }

    if (options == NULL)
        options = allocate_options(window);
    if (options == NULL) {
        g_object_unref(built);
        buttons_free(buttons);
        g_array_free(toggles, TRUE);
        return FALSE;
    }

    memset(&candidate, 0, sizeof candidate);
    candidate.button = button;
    candidate.built = built;
    candidate.buttons = buttons;
    candidate.toggles = toggles;
    candidate.popup_menu = menu;
    candidate.score = score;

    adopt_candidate(options, &candidate);
    register_options(options);

    /* The menu is shown and then closed again: GTK's popup takes its grab and
     * realizes the menu on the way, which cannot be skipped, and the panel's
     * menu is the one that stays open. */
    g_idle_add_full(G_PRIORITY_HIGH_IDLE, pop_down_menu,
                    g_object_ref(menu), g_object_unref);
    return FALSE;
}

/*
 * GtkMenu's "show" signal does not allow emission hooks, so the show handler of
 * its class is wrapped instead: every menu of the process passes through here
 * as it is shown.
 */
static void (*menu_show_parent)(GtkWidget *widget) = NULL;

static void menu_show(GtkWidget *widget)
{
    if (take_over_menu(GTK_MENU(widget)))
        return;

    if (menu_show_parent != NULL)
        menu_show_parent(widget);
}

static gboolean tick(gpointer data)
{
    GList *windows, *entry;

    (void)data;

    if (session == NULL)
        return G_SOURCE_CONTINUE;

    windows = gtk_window_list_toplevels();

    /* A program the settings leave alone keeps its menus: the buttons and the
     * menu bars come back and the registry forgets the window. */
    if (app_is_ignored()) {
        keep_menubars_visible();

        for (entry = windows; entry != NULL; entry = entry->next) {
            GtkWidget *widget = GTK_WIDGET(entry->data);

            if (GTK_IS_WINDOW(widget)
                && g_object_get_data(G_OBJECT(widget), DATA_KEY) != NULL)
                g_object_set_data(G_OBJECT(widget), DATA_KEY, NULL);
        }
        g_list_free(windows);
        return G_SOURCE_CONTINUE;
    }

    /* No longer ignored: let the shell have the menu bars again. */
    if (appmenu_disabled) {
        appmenu_disabled = FALSE;
        g_unsetenv("UBUNTU_MENUPROXY");
        hand_menubars_back();
    }

    for (entry = windows; entry != NULL; entry = entry->next) {
        GtkWidget *widget = GTK_WIDGET(entry->data);
        WindowOptions *options;

        if (!GTK_IS_WINDOW(widget) || !gtk_widget_get_visible(widget))
            continue;
        if (gtk_window_get_window_type(GTK_WINDOW(widget)) == GTK_WINDOW_POPUP)
            continue;

        options = g_object_get_data(G_OBJECT(widget), DATA_KEY);
        if (options == NULL) {
            int checks = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), CHECK_KEY));

            if (checks >= MAX_CHECKS)
                continue;

            options = create_options(GTK_WINDOW(widget));
            if (options == NULL)
                g_object_set_data(G_OBJECT(widget), CHECK_KEY,
                                  GINT_TO_POINTER(checks + 1));
        } else {
            refresh_options(options);
        }

        if (options != NULL) {
            /* An application can show its button again (a rebuilt header bar);
             * the panel still has the menu, so hide it again. */
            if (options->registered)
                hide_source_button(options);
            register_options(options);
        }
    }
    g_list_free(windows);

    return G_SOURCE_CONTINUE;
}

/* --------------------------------------------------------------------- */
/* Module entry point                                                    */
/* --------------------------------------------------------------------- */

void gtk_module_init(void)
{
    GError *error = NULL;

    /*
     * A program the applet's settings leave alone has to keep appmenu-gtk-module
     * out as well: that module hides the menu bars of every GTK3 program in
     * the process while the applet's registrar is on the bus, which would take
     * them out of the program's own window.  It reads UBUNTU_MENUPROXY once,
     * when it is loaded, which is why this module comes first in
     * enabled-gtk-modules.
     */
    if (app_is_ignored()) {
        g_setenv("UBUNTU_MENUPROXY", "0", TRUE);
        appmenu_disabled = TRUE;
    }

    session = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (session == NULL) {
        if (error != NULL)
            g_error_free(error);
        return;
    }

    g_dbus_connection_signal_subscribe(
        session, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        "/org/freedesktop/DBus", OPTIONS_SERVICE, G_DBUS_SIGNAL_FLAGS_NONE,
        on_registry_owner_changed, NULL, NULL);

    /* The applet may already be running when this application starts. */
    {
        GVariant *reply = g_dbus_connection_call_sync(
            session, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "NameHasOwner",
            g_variant_new("(s)", OPTIONS_SERVICE), G_VARIANT_TYPE("(b)"),
            G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);

        if (reply != NULL) {
            g_variant_get(reply, "(b)", &applet_present);
            g_variant_unref(reply);
        }
    }

    /* Applications show their menus themselves; a menu of a header bar button
     * can only be caught as it is shown. */
    {
        GtkWidgetClass *menu_class = GTK_WIDGET_CLASS(g_type_class_ref(GTK_TYPE_MENU));

        menu_show_parent = menu_class->show;
        menu_class->show = menu_show;
        g_type_class_unref(menu_class);
    }


    tick(NULL);
    g_timeout_add(1000, tick, NULL);
}
