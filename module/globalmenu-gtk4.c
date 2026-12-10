/*
 * globalmenu-gtk4.c
 *
 * GTK4 applications keep the menus of their header bar buttons to themselves:
 * GTK4 has no module system any more (enabled-gtk-modules is a GTK3 feature), it
 * no longer exports application menus on D-Bus, and its accessibility tree gives
 * the items of a popover menu neither names nor text.  Nothing outside the
 * process can read such a menu.
 *
 * So this library is loaded into every application of the session with
 * LD_PRELOAD and does nothing at all except inside a GTK4 process.  There it
 * looks for the main menu button of each window, exports that menu as an
 * "Options" menu through the same registry the GTK3 Options module uses, and
 * hides the button, so the menu is shown in the panel instead of twice.
 *
 * Only GIO is linked: GTK is looked up at run time, so preloading this into a
 * process that never loads GTK4 neither loads GTK nor changes anything, and in a
 * GTK3 application (where libgtk-4 is not loaded) it stays inert - the GTK3
 * module handles those.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <stdarg.h>
#include <string.h>

#include <gio/gio.h>

#define OPTIONS_SERVICE "org.cinnamon.GlobalMenu"
#define OPTIONS_OBJECT "/org/cinnamon/GlobalMenu"
#define OPTIONS_IFACE "org.cinnamon.GlobalMenu.Options"
#define EXPORT_PREFIX "/org/cinnamon/GlobalMenu/options/"
#define DATA_KEY "globalmenu-gtk4-options"

/* A menu needs this much of the shape of an application menu (About,
 * Preferences, Quit, ...) before it is taken for one, so that the split button
 * of a file opener, which has none of those, is left alone. */
#define MIN_SCORE 4

/* A Flatpak application's bus proxy does not deliver the applet's
 * NameOwnerChanged, so an applet reload is invisible from inside the sandbox.
 * Registering again now and then is what brings the menus back after one. */
#define REGISTER_REFRESH_US (5 * G_USEC_PER_SEC)

typedef struct {
    GType (*application_get_type)(void);
    GType (*window_get_type)(void);
    gpointer (*window_get_application)(gpointer);
    GType (*menu_button_get_type)(void);
    GType (*popover_menu_get_type)(void);
    GList *(*application_get_windows)(gpointer);
    GMenuModel *(*menu_button_get_menu_model)(gpointer);
    gpointer (*menu_button_get_popover)(gpointer);
    GMenuModel *(*popover_menu_get_menu_model)(gpointer);
    gpointer (*widget_get_first_child)(gpointer);
    gpointer (*widget_get_next_sibling)(gpointer);
    gboolean (*widget_get_visible)(gpointer);
    void (*widget_set_visible)(gpointer, gboolean);
    gpointer (*native_get_surface)(gpointer);
    guint32 (*x11_surface_get_xid)(gpointer);
    gboolean (*widget_activate_action_variant)(gpointer, const char *, GVariant *);
    gboolean (*widget_get_mapped)(gpointer);
    gpointer (*widget_get_root)(gpointer);
    gpointer (*widget_get_parent)(gpointer);
    gboolean (*widget_activate)(gpointer);
    GType (*label_get_type)(void);
    const char *(*label_get_label)(gpointer);
    GType (*separator_get_type)(void);

} Gtk4;

typedef struct {
    GWeakRef window;
    GWeakRef widget;    /* the button of a widget popover, or NULL */
    char *action;
    GVariant *target;   /* owned; the parameter of the item's action, or NULL */
} ItemAction;

typedef struct {
    /* One menu button and the menu it shows, exported as one top-level entry.
     * The buttons are borrowed and reached through weak references. */
    GPtrArray *buttons;   /* GWeakRef* */
    GMenuModel *source;   /* owned; NULL for a menu built from widgets */
    GWeakRef popover;     /* the popover a widget-built menu comes from */
    gboolean widget_based;
    char *name;           /* owned; the entry's label in the panel */
    guint signature;      /* hash of the menu's contents, to drop duplicates */
    gboolean exported;    /* the menu produced at least one item */
} MenuEntry;

typedef struct {
    /* The window owns this state (object data); the buttons are borrowed. */
    gpointer window;
    guint32 xid;
    char *path;
    guint export_id;
    GMenu *wrapper;
    GSimpleActionGroup *actions;
    guint actions_export_id;
    gboolean registered;
    gint64 registered_at;   /* monotonic time of the last successful registration */
    gboolean registering;
    gboolean seen;
    guint attempts;
    guint next_item;
    GPtrArray *menus;     /* MenuEntry* */
} WindowOptions;

static Gtk4 gtk4;
static GDBusConnection *session = NULL;
static guint next_options = 0;

/* Set GLOBALMENU_DEBUG=1 in a process to see what the module makes of it. */
static void debug(const char *format, ...)
{
    va_list args;
    char *text;

    if (g_getenv("GLOBALMENU_DEBUG") == NULL)
        return;
    va_start(args, format);
    text = g_strdup_vprintf(format, args);
    va_end(args);
    g_printerr("globalmenu-gtk4: %s\n", text);
    g_free(text);
}

/* --------------------------------------------------------------------- */
/* Menu inspection                                                       */
/* --------------------------------------------------------------------- */

static const char *skip_underscores(const char *text)
{
    while (text != NULL && (*text == '_' || *text == '&'))
        text++;
    return text;
}

static int score_text(const char *text)
{
    if (text == NULL)
        return 0;
    if (strcmp(text, "Preferences") == 0)
        return 4;
    if (strcmp(text, "Keyboard Shortcuts") == 0)
        return 3;
    if (strcmp(text, "Quit") == 0)
        return 2;
    if (strncmp(text, "About ", 6) == 0 || strcmp(text, "About") == 0)
        return 2;
    if (strcmp(text, "Help") == 0)
        return 1;
    return 0;
}

static int score_action(const char *action)
{
    if (action == NULL)
        return 0;
    if (strstr(action, "preferences") != NULL)
        return 4;
    if (strstr(action, "shortcuts") != NULL)
        return 3;
    if (strstr(action, "quit") != NULL)
        return 2;
    if (strstr(action, "about") != NULL)
        return 2;
    if (strstr(action, "help") != NULL)
        return 1;
    return 0;
}

static char *item_text(GMenuModel *model, int index, const char *attribute)
{
    GVariant *value;
    char *text;

    value = g_menu_model_get_item_attribute_value(model, index, attribute, NULL);
    if (value == NULL)
        return NULL;
    text = g_variant_dup_string(value, NULL);
    g_variant_unref(value);
    return text;
}

/* Only the top level and its sections count: the entries of a submenu belong to
 * an entry of their own, so a "Video Track" submenu full of tracks does not make
 * a menu look like an application menu. */
static int model_score(GMenuModel *model, int depth)
{
    int score = 0, count, i;

    if (model == NULL || depth > 2)
        return 0;

    count = g_menu_model_get_n_items(model);
    for (i = 0; i < count; i++) {
        char *label = item_text(model, i, G_MENU_ATTRIBUTE_LABEL);
        char *action = item_text(model, i, G_MENU_ATTRIBUTE_ACTION);
        GMenuModel *section;

        score += score_text(skip_underscores(label));
        score += score_action(action);
        g_free(label);
        g_free(action);

        section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
        if (section != NULL) {
            score += model_score(section, depth + 1);
            g_object_unref(section);
        }
    }

    return score;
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
    GApplication *app;

    if (g_hash_table_size(names) == 0)
        return FALSE;

    if (name_in_list(names, g_get_prgname())
        || name_in_list(names, g_get_application_name())
        || cmdline_name_in_list(names))
        return TRUE;

    app = g_application_get_default();
    if (app != NULL
        && name_in_list(names, g_application_get_application_id(app)))
        return TRUE;

    return FALSE;
}

/* --------------------------------------------------------------------- */
/* Items and actions                                                     */
/* --------------------------------------------------------------------- */

static gboolean on_item_activate(GSimpleAction *action, GVariant *parameter,
                                 gpointer data)
{
    ItemAction *item = data;
    GObject *widget = g_weak_ref_get(&item->widget);

    (void)action;
    (void)parameter;

    if (widget != NULL) {
        /* An item of a menu the application built from widgets: pressing it is
         * pressing the widget, which runs whatever the application connected. */
        if (g_signal_lookup("clicked", G_OBJECT_TYPE(widget)) != 0)
            g_signal_emit_by_name(widget, "clicked");
        else if (g_signal_lookup("activated", G_OBJECT_TYPE(widget)) != 0)
            g_signal_emit_by_name(widget, "activated");
        else
            gtk4.widget_activate(widget);
        g_object_unref(widget);
        return TRUE;
    }

    {
        GObject *window = g_weak_ref_get(&item->window);

        if (window != NULL) {
            /* In this process the action runs with its parameter and state,
             * exactly as the application's own menu would run it. */
            gtk4.widget_activate_action_variant(window, item->action, item->target);
            g_object_unref(window);
        }
    }
    return TRUE;
}

static void item_action_free(gpointer data, GClosure *closure)
{
    ItemAction *item = data;

    (void)closure;

    g_weak_ref_clear(&item->window);
    g_weak_ref_clear(&item->widget);
    g_free(item->action);
    if (item->target != NULL)
        g_variant_unref(item->target);
    g_free(item);
}

/*
 * lookup_action:
 * The action an item of the application's menu runs.
 *
 * GTK4 exports no action objects of its own, but the actions still live in the
 * process: "app." actions in the GtkApplication, "win." actions in the
 * GtkApplicationWindow.  They carry the state that makes an item a check or
 * radio entry.
 */
static GAction *lookup_action(WindowOptions *options, const char *action)
{
    GObject *window;
    GActionMap *map = NULL;
    const char *name = action;

    /* The menus are first collected before their window's options exist. */
    if (options == NULL)
        return NULL;

    window = G_OBJECT(options->window);

    if (g_str_has_prefix(action, "app.")) {
        GObject *application = G_OBJECT(gtk4.window_get_application(window));

        if (application != NULL && G_IS_ACTION_MAP(application))
            map = G_ACTION_MAP(application);
        name = action + strlen("app.");
    } else if (g_str_has_prefix(action, "win.")) {
        if (G_IS_ACTION_MAP(window))
            map = G_ACTION_MAP(window);
        name = action + strlen("win.");
    } else if (G_IS_ACTION_MAP(window)) {
        map = G_ACTION_MAP(window);
    }

    return map != NULL ? g_action_map_lookup_action(map, name) : NULL;
}

/*
 * item_toggle_state:
 * Whether an item shows a check, and whether it is the checked one.
 *
 * A stateful action with a boolean state is a check entry.  A target of the
 * action's state type makes it one of a group of entries (radio entries): the
 * one whose target the action's state equals is the checked one.  Both are what
 * GTK itself draws in the application's own popover.
 */
static gboolean item_toggle_state(WindowOptions *options, const char *action,
                                  GVariant *target, gboolean *checked)
{
    GAction *real;
    GVariant *state;

    *checked = FALSE;
    if (action == NULL)
        return FALSE;

    real = lookup_action(options, action);
    if (real == NULL)
        return FALSE;

    state = g_action_get_state(real);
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

static void add_item(WindowOptions *options, GMenu *target, const char *label,
                     const char *action, GVariant *icon, GVariant *item_target,
                     gboolean toggle, gboolean checked)
{
    ItemAction *data;
    GSimpleAction *simple;
    GMenuItem *item;
    char name[32], full[40];
    guint index = options->next_item++;

    g_snprintf(name, sizeof name, "item%u", index);

    /* The panel cannot activate the application's own action names: GTK4 exports
     * no action paths for its windows.  Every item therefore gets an action of
     * ours (the "unity." prefix the applet takes for actions of its own menu)
     * that runs the original action inside this process. */
    if (toggle && item_target != NULL)
        simple = g_simple_action_new_stateful(name, g_variant_get_type(item_target),
                                              item_target);
    else if (toggle)
        simple = g_simple_action_new_stateful(name, G_VARIANT_TYPE_BOOLEAN,
                                              g_variant_new_boolean(checked));
    else
        simple = g_simple_action_new(name, NULL);
    data = g_new0(ItemAction, 1);
    data->action = g_strdup(action);
    if (toggle && item_target != NULL)
        data->target = g_variant_ref(item_target);
    g_weak_ref_init(&data->window, options->window);
    g_weak_ref_init(&data->widget, NULL);
    g_signal_connect_data(G_OBJECT(simple), "activate",
                          G_CALLBACK(on_item_activate), data,
                          (GClosureNotify)item_action_free, 0);
    g_action_map_add_action(G_ACTION_MAP(options->actions), G_ACTION(simple));
    g_object_unref(simple);

    g_snprintf(full, sizeof full, "unity.%s", name);
    item = g_menu_item_new(label, full);
    if (icon != NULL)
        g_menu_item_set_attribute_value(item, G_MENU_ATTRIBUTE_ICON, icon);
    if (toggle) {
        g_menu_item_set_attribute_value(item, "toggle-state",
                                        g_variant_new_int32(checked ? 1 : 0));
        if (item_target != NULL)
            g_menu_item_set_attribute_value(item, G_MENU_ATTRIBUTE_TARGET,
                                            item_target);
    }
    g_menu_append_item(target, item);
    g_object_unref(item);
}

static int append_items(WindowOptions *options, GMenu *target, GMenuModel *source,
                        int depth);

static int append_item(WindowOptions *options, GMenu *target, GMenuModel *source,
                       int index, int depth)
{
    char *label = item_text(source, index, G_MENU_ATTRIBUTE_LABEL);
    char *action = item_text(source, index, G_MENU_ATTRIBUTE_ACTION);
    GVariant *icon = g_menu_model_get_item_attribute_value(
        source, index, G_MENU_ATTRIBUTE_ICON, NULL);
    GVariant *item_target = g_menu_model_get_item_attribute_value(
        source, index, G_MENU_ATTRIBUTE_TARGET, NULL);
    const char *text = label != NULL ? skip_underscores(label) : NULL;
    GMenuModel *link;
    GMenu *built;
    gboolean checked = FALSE;
    int added;

    link = g_menu_model_get_item_link(source, index, G_MENU_LINK_SUBMENU);
    if (link != NULL) {
        built = g_menu_new();
        added = append_items(options, built, link, depth + 1);
        if (added > 0) {
            GMenuItem *entry = g_menu_item_new(text, NULL);

            if (icon != NULL)
                g_menu_item_set_attribute_value(entry, G_MENU_ATTRIBUTE_ICON, icon);
            g_menu_item_set_submenu(entry, G_MENU_MODEL(built));
            g_menu_append_item(target, entry);
            g_object_unref(entry);
        }
        g_object_unref(built);
        g_object_unref(link);
        g_free(label);
        g_free(action);
        if (icon != NULL)
            g_variant_unref(icon);
        if (item_target != NULL)
            g_variant_unref(item_target);
        return added;
    }

    link = g_menu_model_get_item_link(source, index, G_MENU_LINK_SECTION);
    if (link != NULL) {
        built = g_menu_new();
        added = append_items(options, built, link, depth + 1);
        if (added > 0)
            g_menu_append_section(target, text, G_MENU_MODEL(built));
        g_object_unref(built);
        g_object_unref(link);
        g_free(label);
        g_free(action);
        if (icon != NULL)
            g_variant_unref(icon);
        if (item_target != NULL)
            g_variant_unref(item_target);
        return added;
    }

    if (text != NULL && action != NULL) {
        gboolean toggle = item_toggle_state(options, action, item_target, &checked);

        add_item(options, target, text, action, icon, item_target, toggle, checked);
    } else if (text != NULL) {
        GMenuItem *entry = g_menu_item_new(text, NULL);

        if (icon != NULL)
            g_menu_item_set_attribute_value(entry, G_MENU_ATTRIBUTE_ICON, icon);
        g_menu_append_item(target, entry);
        g_object_unref(entry);
    }

    g_free(label);
    g_free(action);
    if (icon != NULL)
        g_variant_unref(icon);
    if (item_target != NULL)
        g_variant_unref(item_target);
    return 1;
}

static int append_items(WindowOptions *options, GMenu *target, GMenuModel *source,
                        int depth)
{
    int count, i, added = 0;

    if (source == NULL || depth > 4)
        return 0;

    count = g_menu_model_get_n_items(source);
    for (i = 0; i < count; i++)
        added += append_item(options, target, source, i, depth);

    return added;
}

/*
 * Widget popovers:
 * A menu the application builds from widgets instead of a GMenuModel.
 *
 * libadwaita programs (Planify among them) put their Preferences/About/Quit
 * items into a popover of their own and open it from a plain button.  There is
 * no model to read, so the items are collected from the widgets, each one runs
 * the widget in this process, and the popover itself is kept from opening in
 * the window: the panel shows it instead.
 */

static void add_widget_item(WindowOptions *options, GMenu *target, gpointer widget,
                            const char *label, gboolean toggle, gboolean checked)
{
    ItemAction *data;
    GSimpleAction *simple;
    GMenuItem *item;
    char name[32], full[40];
    guint index = options->next_item++;

    g_snprintf(name, sizeof name, "item%u", index);
    if (toggle)
        simple = g_simple_action_new_stateful(name, NULL,
                                              g_variant_new_boolean(checked));
    else
        simple = g_simple_action_new(name, NULL);

    data = g_new0(ItemAction, 1);
    g_weak_ref_init(&data->window, NULL);
    g_weak_ref_init(&data->widget, widget);
    g_signal_connect_data(G_OBJECT(simple), "activate",
                          G_CALLBACK(on_item_activate), data,
                          (GClosureNotify)item_action_free, 0);
    g_action_map_add_action(G_ACTION_MAP(options->actions), G_ACTION(simple));
    g_object_unref(simple);

    g_snprintf(full, sizeof full, "unity.%s", name);
    item = g_menu_item_new(label, full);
    if (toggle)
        g_menu_item_set_attribute_value(item, "toggle-state",
                                        g_variant_new_int32(checked ? 1 : 0));
    g_menu_append_item(target, item);
    g_object_unref(item);
}

/* The text inside a row, however deeply the application buried its label. */
static char *label_text_below(gpointer widget, int depth)
{
    gpointer child;

    if (widget == NULL || depth > 3 || gtk4.label_get_type == NULL)
        return NULL;

    for (child = gtk4.widget_get_first_child(widget); child != NULL;
         child = gtk4.widget_get_next_sibling(child)) {
        char *text;

        if (G_TYPE_CHECK_INSTANCE_TYPE(child, gtk4.label_get_type())) {
            const char *value = gtk4.label_get_label(child);

            if (value != NULL && *value != '\0')
                return g_strdup(value);
        }

        text = label_text_below(child, depth + 1);
        if (text != NULL)
            return text;
    }

    return NULL;
}

/* A label that carries markup shows its entities (&amp;); the panel shows text. */
static char *plain_text(const char *text)
{
    GString *out = g_string_new(NULL);
    const char *at = text;

    while (*at != '\0') {
        if (g_str_has_prefix(at, "&amp;")) {
            g_string_append_c(out, '&');
            at += 5;
        } else if (g_str_has_prefix(at, "&lt;")) {
            g_string_append_c(out, '<');
            at += 4;
        } else if (g_str_has_prefix(at, "&gt;")) {
            g_string_append_c(out, '>');
            at += 4;
        } else if (g_str_has_prefix(at, "&quot;")) {
            g_string_append_c(out, '"');
            at += 6;
        } else if (g_str_has_prefix(at, "&apos;")) {
            g_string_append_c(out, '\'');
            at += 6;
        } else if (g_str_has_prefix(at, "&#39;")) {
            g_string_append_c(out, '\'');
            at += 5;
        } else {
            g_string_append_c(out, *at);
            at++;
        }
    }

    return g_string_free(out, FALSE);
}

/* Whether a property can be read (Planify declares write-only ones). */
static gboolean can_read_property(gpointer widget, const char *name)
{
    GParamSpec *spec = g_object_class_find_property(G_OBJECT_GET_CLASS(widget), name);

    return spec != NULL && (spec->flags & G_PARAM_READABLE) != 0;
}

/* The text a row shows, however the application set it. */
static char *widget_text(gpointer widget)
{
    char *text = NULL;

    if (can_read_property(widget, "label")) {
        char *value = NULL;

        g_object_get(widget, "label", &value, NULL);
        if (value != NULL && *value != '\0')
            text = value;
        else
            g_free(value);
    }

    if (text == NULL && can_read_property(widget, "title")) {
        char *value = NULL;

        g_object_get(widget, "title", &value, NULL);
        if (value != NULL && *value != '\0')
            text = value;
        else
            g_free(value);
    }

    if (text == NULL && can_read_property(widget, "text")) {
        char *value = NULL;

        g_object_get(widget, "text", &value, NULL);
        if (value != NULL && *value != '\0')
            text = value;
        else
            g_free(value);
    }

    if (text == NULL)
        text = label_text_below(widget, 0);

    if (text != NULL && strchr(text, '&') != NULL) {
        char *plain = plain_text(text);

        g_free(text);
        text = plain;
    }

    return text;
}

static int build_widget_menu(WindowOptions *options, GMenu *menu, gpointer parent,
                             int depth)
{
    gpointer child;
    int added = 0;

    if (parent == NULL || depth > 4)
        return 0;

    for (child = gtk4.widget_get_first_child(parent); child != NULL;
         child = gtk4.widget_get_next_sibling(child)) {
        char *text;
        gboolean toggle = FALSE, checked = FALSE;

        if (!gtk4.widget_get_visible(child))
            continue;

        if (gtk4.separator_get_type != NULL &&
            G_TYPE_CHECK_INSTANCE_TYPE(child, gtk4.separator_get_type()))
            continue;

        /* Rows are often wrapped in a box or a list; the clickable widget is
         * the one that carries the "clicked" (or libadwaita's "activated")
         * signal. */
        if (g_signal_lookup("clicked", G_OBJECT_TYPE(child)) == 0 &&
            g_signal_lookup("activated", G_OBJECT_TYPE(child)) == 0) {
            added += build_widget_menu(options, menu, child, depth + 1);
            continue;
        }

        text = widget_text(child);
        if (text == NULL || *text == '\0') {
            g_free(text);
            continue;
        }

        if (can_read_property(child, "active")) {
            gboolean active = FALSE;

            g_object_get(child, "active", &active, NULL);
            toggle = TRUE;
            checked = active;
        }

        add_widget_item(options, menu, child, skip_underscores(text), toggle, checked);
        g_free(text);
        added++;
    }

    return added;
}

/* What a widget popover says, without building a menu from it. */
static int popover_widget_score(gpointer parent, int depth)
{
    gpointer child;
    int score = 0;

    if (parent == NULL || depth > 4)
        return 0;

    for (child = gtk4.widget_get_first_child(parent); child != NULL;
         child = gtk4.widget_get_next_sibling(child)) {
        char *text;

        if (!gtk4.widget_get_visible(child))
            continue;

        if (g_signal_lookup("clicked", G_OBJECT_TYPE(child)) == 0 &&
            g_signal_lookup("activated", G_OBJECT_TYPE(child)) == 0) {
            score += popover_widget_score(child, depth + 1);
            continue;
        }

        text = widget_text(child);
        if (text != NULL) {
            score += score_text(skip_underscores(text));
            g_free(text);
        }
    }

    return score;
}

/* A hash of the rows a widget popover shows, so a changed one is rebuilt. */
static guint popover_widget_signature(gpointer parent, int depth)
{
    gpointer child;
    guint hash = 0;

    if (parent == NULL || depth > 4)
        return 0;

    for (child = gtk4.widget_get_first_child(parent); child != NULL;
         child = gtk4.widget_get_next_sibling(child)) {
        char *text;

        if (!gtk4.widget_get_visible(child))
            continue;

        if (g_signal_lookup("clicked", G_OBJECT_TYPE(child)) == 0 &&
            g_signal_lookup("activated", G_OBJECT_TYPE(child)) == 0) {
            hash = hash * 31 + popover_widget_signature(child, depth + 1);
            continue;
        }

        text = widget_text(child);
        if (text != NULL) {
            hash = hash * 31 + g_str_hash(text);
            if (can_read_property(child, "active")) {
                gboolean active = FALSE;

                g_object_get(child, "active", &active, NULL);
                hash = hash * 31 + (active ? 1 : 0);
            }
            g_free(text);
        }
    }

    return hash;
}

/* --------------------------------------------------------------------- */
/* Naming the menus                                                      */
/* --------------------------------------------------------------------- */

typedef struct {
    int file;
    int edit;
    int view;
    int playback;
    int help;
} MenuWords;

static gboolean token_has_stem(const char *token, const char * const *stems)
{
    for (; *stems != NULL; stems++) {
        if (g_str_has_prefix(token, *stems))
            return TRUE;
    }
    return FALSE;
}

/*
 * count_words:
 * Add the signals of one label or action name to @words.
 *
 * Words are matched against stems, so "Open File" counts as file and
 * "Preferences" as the application menu.  Action names ("app.open-file") are
 * untranslated and are the more reliable signal; labels are counted too
 * because many menus have no actions of their own.
 */
static void count_words(MenuWords *words, const char *text)
{
    static const char * const file_words[] = {
        "open", "save", "export", "import", "print", "recent", "close", NULL
    };
    static const char * const edit_words[] = {
        "undo", "redo", "cut", "copy", "paste", "select", "find", "replace", NULL
    };
    static const char * const view_words[] = {
        "zoom", "fullscreen", "sidebar", "layout", "show", "hide", NULL
    };
    static const char * const playback_words[] = {
        "play", "pause", "next", "previous", "volume", "mute", "subtitle",
        "audio", "video", "track", "seek", "speed", "chapter", NULL
    };
    static const char * const help_words[] = {
        "help", NULL
    };
    char *lower, **tokens;
    int i;

    if (text == NULL)
        return;

    lower = g_ascii_strdown(text, -1);
    tokens = g_strsplit_set(lower, " \t\n._-/:,()[]{}+&", -1);

    for (i = 0; tokens[i] != NULL; i++) {
        if (tokens[i][0] == '\0')
            continue;
        if (token_has_stem(tokens[i], file_words))
            words->file++;
        else if (token_has_stem(tokens[i], edit_words))
            words->edit++;
        else if (token_has_stem(tokens[i], view_words))
            words->view++;
        else if (token_has_stem(tokens[i], playback_words))
            words->playback++;
        else if (token_has_stem(tokens[i], help_words))
            words->help++;
    }

    g_strfreev(tokens);
    g_free(lower);
}

static void count_model_words(MenuWords *words, GMenuModel *model, int depth)
{
    int count, i;

    if (model == NULL || depth > 2)
        return;

    count = g_menu_model_get_n_items(model);
    for (i = 0; i < count; i++) {
        char *label = item_text(model, i, G_MENU_ATTRIBUTE_LABEL);
        char *action = item_text(model, i, G_MENU_ATTRIBUTE_ACTION);
        GMenuModel *link;

        count_words(words, label);
        count_words(words, action);
        g_free(label);
        g_free(action);

        link = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
        if (link != NULL) {
            count_model_words(words, link, depth + 1);
            g_object_unref(link);
        }

        link = g_menu_model_get_item_link(model, i, G_MENU_LINK_SUBMENU);
        if (link != NULL) {
            count_model_words(words, link, depth + 1);
            g_object_unref(link);
        }
    }
}

/*
 * hash_model:
 * A hash of everything that is shown from @model, check states included: the
 * panel's menu is rebuilt when an entry's state changes, so the ticks shown
 * there follow the ones of the application without a menu of its own.
 */
static void hash_model(WindowOptions *options, GMenuModel *model, int depth,
                       GString *text)
{
    int count, i;

    if (model == NULL || depth > 3)
        return;

    count = g_menu_model_get_n_items(model);
    g_string_append_printf(text, "[%d", count);

    for (i = 0; i < count; i++) {
        char *label = item_text(model, i, G_MENU_ATTRIBUTE_LABEL);
        char *action = item_text(model, i, G_MENU_ATTRIBUTE_ACTION);
        GVariant *target = g_menu_model_get_item_attribute_value(
            model, i, G_MENU_ATTRIBUTE_TARGET, NULL);
        gboolean toggle = FALSE, checked = FALSE;
        GMenuModel *link;

        if (action != NULL)
            toggle = item_toggle_state(options, action, target, &checked);

        g_string_append_printf(text, "|%s|%s|%d%d", label != NULL ? label : "",
                               action != NULL ? action : "", toggle, checked);
        g_free(label);
        g_free(action);
        if (target != NULL)
            g_variant_unref(target);

        link = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
        if (link != NULL) {
            hash_model(options, link, depth + 1, text);
            g_object_unref(link);
        }

        link = g_menu_model_get_item_link(model, i, G_MENU_LINK_SUBMENU);
        if (link != NULL) {
            hash_model(options, link, depth + 1, text);
            g_object_unref(link);
        }
    }

    g_string_append_c(text, ']');
}

static guint model_signature(WindowOptions *options, GMenuModel *model)
{
    GString *text = g_string_new(NULL);
    guint signature;

    hash_model(options, model, 0, text);
    signature = g_str_hash(text->str);
    g_string_free(text, TRUE);
    return signature;
}

/*
 * menu_label_name:
 * The name a button's own label gives its menu.
 *
 * Applications label a menu button "Menu" alone when the label says nothing
 * about what the button holds; such a menu is the application's own, so it
 * joins the Options menu.  A label that carries the word next to others names
 * the menu with the other words: "Main Menu" becomes "Main".  NULL means the
 * label does not carry the word at all.
 */
static char *menu_label_name(const char *label)
{
    char **words, *name;
    GString *kept;
    guint total = 0, kept_words = 0, i;

    name = g_strstrip(g_strdup(skip_underscores(label)));
    words = g_strsplit_set(name, " \t", -1);
    kept = g_string_new(NULL);

    for (i = 0; words[i] != NULL; i++) {
        if (words[i][0] == '\0')
            continue;

        total++;
        if (g_ascii_strcasecmp(words[i], "Menu") == 0)
            continue;

        if (kept_words > 0)
            g_string_append_c(kept, ' ');
        g_string_append(kept, words[i]);
        kept_words++;
    }

    g_strfreev(words);
    g_free(name);

    if (kept_words == total) {
        g_string_free(kept, TRUE);
        return NULL;
    }

    if (kept_words == 0) {
        g_string_free(kept, TRUE);
        return g_strdup("Options");
    }

    name = g_strdup(kept->str);
    g_string_free(kept, TRUE);
    return name;
}

/*
 * menu_name:
 * The name of the panel entry for @button's menu.
 *
 * The hamburger icon and an application-menu shape decide "Options" first;
 * otherwise the contents are classified, which is how an Open/Save/Recent
 * menu becomes "File".  Unclassifiable menus fall back to the button's own
 * label or tooltip.  A name is never invented from a single item, so a button
 * that only performs an action has nothing to name.
 */
static char *menu_name(gpointer button, GMenuModel *model)
{
    char *icon = NULL, *label = NULL, *tooltip = NULL;
    char *name, *named;
    MenuWords words = { 0, 0, 0, 0, 0 };

    g_object_get(button, "icon-name", &icon, "label", &label,
                 "tooltip-text", &tooltip, NULL);

    if ((icon != NULL && strstr(icon, "open-menu") != NULL) ||
        model_score(model, 0) >= MIN_SCORE) {
        name = g_strdup("Options");
    } else {
        const char *text = NULL;

        count_model_words(&words, model, 0);

        /* The label names the menu; the tooltip only when there is none. */
        if (label != NULL && skip_underscores(label)[0] != '\0' &&
                 g_utf8_strlen(label, -1) <= 24)
            text = label;
        else if (tooltip != NULL && skip_underscores(tooltip)[0] != '\0' &&
                 g_utf8_strlen(tooltip, -1) <= 24)
            text = tooltip;

        named = text != NULL ? menu_label_name(text) : NULL;

        if (words.file >= 2)
            name = g_strdup("File");
        else if (words.edit >= 2)
            name = g_strdup("Edit");
        else if (words.view >= 2)
            name = g_strdup("View");
        else if (words.playback >= 2)
            name = g_strdup("Playback");
        else if (words.help >= 1)
            name = g_strdup("Help");
        else if (named != NULL)
            name = named;
        else if (text != NULL)
            name = g_strdup(skip_underscores(text));
        else
            /* Nothing names this menu: it is the application's own. */
            name = g_strdup("Options");

        if (name != named)
            g_free(named);
    }

    g_free(icon);
    g_free(label);
    g_free(tooltip);
    return name;
}

/* The panel keeps one menu per label, so two buttons cannot share a name. */
static void make_names_unique(GPtrArray *menus)
{
    GHashTable *used = g_hash_table_new(g_str_hash, g_str_equal);
    guint i;

    for (i = 0; i < menus->len; i++) {
        MenuEntry *entry = g_ptr_array_index(menus, i);
        char *base, *name;
        guint suffix = 2;

        /* Every menu named Options is shown as one menu (rebuild_menu), so
         * those names stay as they are. */
        if (g_ascii_strcasecmp(entry->name, "Options") == 0)
            continue;

        base = g_strdup(entry->name);
        name = g_strdup(base);

        while (g_hash_table_contains(used, name)) {
            g_free(name);
            name = g_strdup_printf("%s %u", base, suffix++);
        }

        g_free(entry->name);
        entry->name = name;
        g_hash_table_add(used, entry->name);
        g_free(base);
    }

    g_hash_table_destroy(used);
}

/* --------------------------------------------------------------------- */
/* The exported menu                                                     */
/* --------------------------------------------------------------------- */

static gpointer entry_button(MenuEntry *entry, guint index)
{
    GWeakRef *ref = g_ptr_array_index(entry->buttons, index);

    return g_weak_ref_get(ref);   /* caller unrefs */
}

/*
 * update_button_visibility:
 * Hide the buttons whose menus the panel shows, and show the rest.
 *
 * A button is only hidden once the panel has the menu (registration
 * succeeded); until then, and if its menu could not be exported, the button
 * stays where the application put it.
 */
/* Set while a popover is being taken: GTK is in the middle of opening it, and
 * hiding its button right then upsets it.  The next pass hides the button. */
static gboolean inside_popup = FALSE;

static void update_button_visibility(WindowOptions *options)
{
    guint i, j;

    if (inside_popup)
        return;

    for (i = 0; options->menus != NULL && i < options->menus->len; i++) {
        MenuEntry *entry = g_ptr_array_index(options->menus, i);
        gboolean hide = options->registered && entry->exported;

        for (j = 0; j < entry->buttons->len; j++) {
            GObject *button = entry_button(entry, j);

            if (button != NULL) {
                gtk4.widget_set_visible(button, !hide);
                g_object_unref(button);
            }
        }
    }

}

static void rebuild_menu(WindowOptions *options)
{
    GError *error = NULL;
    GMenu *options_menu = NULL;   /* the one Options menu of the window */
    guint i;

    if (options->actions_export_id != 0) {
        g_dbus_connection_unexport_action_group(session, options->actions_export_id);
        options->actions_export_id = 0;
    }
    if (options->actions != NULL)
        g_object_unref(options->actions);
    options->actions = g_simple_action_group_new();
    options->next_item = 0;

    g_menu_remove_all(options->wrapper);

    for (i = 0; options->menus != NULL && i < options->menus->len; i++) {
        MenuEntry *entry = g_ptr_array_index(options->menus, i);
        GMenu *inner = g_menu_new();

        if (entry->widget_based) {
            GObject *popover = g_weak_ref_get(&entry->popover);

            entry->exported = popover != NULL &&
                build_widget_menu(options, inner, popover, 0) > 0;
            if (popover != NULL)
                g_object_unref(popover);
        } else {
            entry->exported = append_items(options, inner, entry->source, 0) > 0;
        }
        if (!entry->exported) {
            g_object_unref(inner);
            continue;
        }

        /* The application's own menu and a button labelled "Menu" both name
         * their menu Options: the rows of the second one are appended to the
         * first one instead of standing next to it. */
        if (g_ascii_strcasecmp(entry->name, "Options") == 0) {
            if (options_menu != NULL) {
                g_menu_append_section(options_menu, NULL, G_MENU_MODEL(inner));
                g_object_unref(inner);
                continue;
            }
            options_menu = inner;   /* kept alive by the wrapper */
        }

        g_menu_append_submenu(options->wrapper, entry->name,
                              G_MENU_MODEL(inner));
        g_object_unref(inner);
    }


    options->actions_export_id = g_dbus_connection_export_action_group(
        session, options->path, G_ACTION_GROUP(options->actions), &error);
    if (error != NULL)
        g_error_free(error);

    update_button_visibility(options);
}

/* --------------------------------------------------------------------- */
/* The applet's registry                                                 */
/* --------------------------------------------------------------------- */

static void on_register_done(GObject *source, GAsyncResult *result, gpointer data)
{
    WindowOptions *options = data;
    GError *error = NULL;
    GVariant *reply;

    options->registering = FALSE;

    reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    debug("register %u: %s", options->xid,
          reply != NULL ? "ok" : (error != NULL ? error->message : "?"));
    if (reply != NULL) {
        options->registered = TRUE;
        options->registered_at = g_get_monotonic_time();
        g_variant_unref(reply);
        update_button_visibility(options);
        return;
    }

    if (error != NULL) {
        /* No applet on the bus: the menu is not shown anywhere, so the buttons
         * have to come back. */
        if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
            g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
            update_button_visibility(options);
        g_error_free(error);
    }
}

static void register_options(WindowOptions *options)
{
    if (options->registered || options->registering || session == NULL)
        return;

    /* The applet may not be running (yet): retry, but not on every pass. */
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

    options->registered = FALSE;
    g_dbus_connection_call(
        session, OPTIONS_SERVICE, OPTIONS_OBJECT, OPTIONS_IFACE, "UnregisterOptions",
        g_variant_new("(u)", options->xid), NULL, G_DBUS_CALL_FLAGS_NONE, 1000,
        NULL, NULL, NULL);
}

/* The registry lives in the applet, which is a new process object after every
 * reload, so each window registers again when the name changes hands. */
static void on_registry_owner_changed(GDBusConnection *conn, const char *sender,
                                      const char *path, const char *iface,
                                      const char *signal, GVariant *params,
                                      gpointer data)
{
    GApplication *app = g_application_get_default();
    GList *windows, *entry;

    (void)conn; (void)sender; (void)path; (void)iface; (void)signal; (void)params;
    (void)data;

    if (app == NULL || !G_TYPE_CHECK_INSTANCE_TYPE(app, gtk4.application_get_type()))
        return;

    windows = gtk4.application_get_windows(app);   /* GTK keeps this list */
    for (entry = windows; entry != NULL; entry = entry->next) {
        WindowOptions *options = g_object_get_data(entry->data, DATA_KEY);

        if (options == NULL)
            continue;
        options->registered = FALSE;
        options->attempts = 0;
        register_options(options);
    }
}

/* --------------------------------------------------------------------- */
/* Per-window state                                                      */
/* --------------------------------------------------------------------- */

static void free_options(WindowOptions *options)
{
    /* The registry is told before the flag that says there is something to
     * tell it is cleared: unregister_options sends nothing otherwise.  Without
     * this the applet keeps the window id pointing at a menu that no longer
     * exists, and a window opened again with the same id (X11 reuses them)
     * shows only the application name until the focus changes. */
    unregister_options(options);

    options->registered = FALSE;   /* restore every button */
    update_button_visibility(options);

    if (options->menus != NULL) {
        g_ptr_array_free(options->menus, TRUE);
        options->menus = NULL;
    }


    if (session != NULL) {
        if (options->actions_export_id != 0)
            g_dbus_connection_unexport_action_group(session, options->actions_export_id);
        if (options->export_id != 0)
            g_dbus_connection_unexport_menu_model(session, options->export_id);
    }
    if (options->actions != NULL)
        g_object_unref(options->actions);
    if (options->wrapper != NULL)
        g_object_unref(options->wrapper);
    g_free(options->path);
    g_free(options);
}

static void on_window_destroyed(gpointer data)
{
    free_options((WindowOptions *)data);
}

static guint32 window_xid(gpointer window)
{
    gpointer surface;

    if (gtk4.native_get_surface == NULL || gtk4.x11_surface_get_xid == NULL)
        return 0;

    surface = gtk4.native_get_surface(window);
    if (surface == NULL)
        return 0;
    if (strstr(G_OBJECT_TYPE_NAME(surface), "X11") == NULL)
        return 0;

    return gtk4.x11_surface_get_xid(surface);
}

static GMenuModel *button_model(gpointer button)
{
    GMenuModel *model;
    gpointer popover;

    model = gtk4.menu_button_get_menu_model(button);
    if (model != NULL)
        return model;

    popover = gtk4.menu_button_get_popover(button);
    if (popover != NULL &&
        G_TYPE_CHECK_INSTANCE_TYPE(popover, gtk4.popover_menu_get_type()))
        return gtk4.popover_menu_get_menu_model(popover);

    return NULL;
}

static void button_ref_free(gpointer data)
{
    GWeakRef *ref = data;

    g_weak_ref_clear(ref);
    g_free(ref);
}

static void menu_entry_free(gpointer data)
{
    MenuEntry *entry = data;

    g_ptr_array_free(entry->buttons, TRUE);
    if (entry->source != NULL)
        g_object_unref(entry->source);
    g_weak_ref_clear(&entry->popover);
    g_free(entry->name);
    g_free(entry);
}

/*
 * button_is_known:
 * Whether @button is one the module already hides for a menu.
 *
 * Hiding a button makes it invisible, so without this its own menu would
 * disappear on the next pass and the window would oscillate between "button
 * hidden, menu exported" and "no button, no menu".
 */
static gboolean button_is_known(WindowOptions *options, gpointer button)
{
    guint i, j;

    if (options == NULL || options->menus == NULL)
        return FALSE;

    for (i = 0; i < options->menus->len; i++) {
        MenuEntry *entry = g_ptr_array_index(options->menus, i);

        for (j = 0; j < entry->buttons->len; j++) {
            GObject *known = entry_button(entry, j);

            if (known != NULL) {
                gboolean same = known == G_OBJECT(button);
                g_object_unref(known);
                if (same)
                    return TRUE;
            }
        }
    }

    return FALSE;
}

/*
 * collect_buttons:
 * Every menu button of @widget that really opens a menu.
 *
 * Only GtkMenuButtons with a non-empty menu model count: a plain button that
 * performs an action is not a menu, and a button that builds a custom popover
 * instead of a menu is left alone too.  Buttons the module already hides stay
 * in, but a button the application itself hides (the inactive header bar
 * Celluloid keeps for its video area) does not, so a window's menus are the
 * ones on screen.
 */
static void collect_buttons(gpointer widget, int depth, GPtrArray *buttons,
                            WindowOptions *options)
{
    gpointer child;

    if (widget == NULL || depth > 40)
        return;

    if (G_TYPE_CHECK_INSTANCE_TYPE(widget, gtk4.menu_button_get_type())) {
        GMenuModel *model = button_model(widget);
        gpointer         popover = gtk4.menu_button_get_popover(widget);


        if (model != NULL && g_menu_model_get_n_items(model) > 0 &&
            (gtk4.widget_get_visible(widget) || button_is_known(options, widget)))
            g_ptr_array_add(buttons, widget);
        /* A libadwaita hamburger menu is a menu button with a popover the
         * application builds from widgets; it has no model at all. */
        else if (model == NULL && popover != NULL &&
                 gtk4.popover_menu_get_type != NULL &&
                 !G_TYPE_CHECK_INSTANCE_TYPE(popover, gtk4.popover_menu_get_type()) &&
                 popover_widget_score(popover, 0) >= MIN_SCORE &&
                 (gtk4.widget_get_visible(widget) || button_is_known(options, widget)))
            g_ptr_array_add(buttons, widget);
        return;
    }

    for (child = gtk4.widget_get_first_child(widget); child != NULL;
         child = gtk4.widget_get_next_sibling(child))
        collect_buttons(child, depth + 1, buttons, options);
}

/*
 * collect_menus:
 * The window's menus, one entry per distinct menu.
 *
 * Two buttons can show the same menu (one visible, one in a hidden header
 * bar); they share an entry, so the menu is shown once and both buttons are
 * dealt with together.  Contents are compared as well, so two models with the
 * same items are not exported twice.
 */
static GPtrArray *collect_menus(gpointer window, WindowOptions *options)
{
    GPtrArray *candidates = g_ptr_array_new();
    GPtrArray *menus = g_ptr_array_new_with_free_func(menu_entry_free);
    guint i, j;

    collect_buttons(window, 0, candidates, options);

    for (i = 0; i < candidates->len; i++) {
        gpointer button = g_ptr_array_index(candidates, i);
        GMenuModel *model = button_model(button);
        MenuEntry *entry = NULL;
        GWeakRef *ref;
        guint signature;

        if (model == NULL) {
            gpointer popover = gtk4.menu_button_get_popover(button);

            if (popover == NULL)
                continue;

            for (j = 0; j < menus->len; j++) {
                MenuEntry *existing = g_ptr_array_index(menus, j);
                GObject *known;

                if (!existing->widget_based)
                    continue;
                known = g_weak_ref_get(&existing->popover);
                if (known == G_OBJECT(popover)) {
                    entry = existing;
                    g_object_unref(known);
                    break;
                }
                if (known != NULL)
                    g_object_unref(known);
            }

            if (entry == NULL) {
                entry = g_new0(MenuEntry, 1);
                entry->buttons = g_ptr_array_new_with_free_func(button_ref_free);
                entry->widget_based = TRUE;
                g_weak_ref_init(&entry->popover, popover);
                entry->signature = popover_widget_signature(popover, 0);
                entry->name = g_strdup("Options");
                g_ptr_array_add(menus, entry);
            }

            ref = g_new0(GWeakRef, 1);
            g_weak_ref_init(ref, button);
            g_ptr_array_add(entry->buttons, ref);
            continue;
        }

        signature = model_signature(options, model);

        for (j = 0; j < menus->len; j++) {
            MenuEntry *existing = g_ptr_array_index(menus, j);

            if (existing->source == model || existing->signature == signature) {
                entry = existing;
                break;
            }
        }

        if (entry == NULL) {
            entry = g_new0(MenuEntry, 1);
            entry->source = g_object_ref(model);
            entry->buttons = g_ptr_array_new_with_free_func(button_ref_free);
            entry->signature = signature;
            entry->name = menu_name(button, model);
            g_weak_ref_init(&entry->popover, NULL);
            g_ptr_array_add(menus, entry);
        }

        ref = g_new0(GWeakRef, 1);
        g_weak_ref_init(ref, button);
        g_ptr_array_add(entry->buttons, ref);
    }

    g_ptr_array_free(candidates, TRUE);
    make_names_unique(menus);
    return menus;
}

static WindowOptions *create_options(gpointer window, gboolean allow_empty)
{
    WindowOptions *options;
    GPtrArray *menus;
    GError *error = NULL;

    /* The applet looks windows up by X11 id; without one the menus could not be
     * shown anywhere, so the buttons are left alone. */
    if (window_xid(window) == 0)
        return NULL;

    menus = collect_menus(window, NULL);
    debug("window %u: %u menu(s)", window_xid(window), menus->len);
    if (menus->len == 0 && !allow_empty) {
        g_ptr_array_free(menus, TRUE);
        return NULL;
    }

    options = g_new0(WindowOptions, 1);
    options->window = window;
    options->xid = window_xid(window);
    options->path = g_strdup_printf(EXPORT_PREFIX "%u", next_options++);
    options->wrapper = g_menu_new();
    options->actions = g_simple_action_group_new();
    options->menus = menus;
    rebuild_menu(options);

    options->export_id = g_dbus_connection_export_menu_model(
        session, options->path, G_MENU_MODEL(options->wrapper), &error);
    if (error != NULL) {
        g_error_free(error);
        options->export_id = 0;
        free_options(options);
        return NULL;
    }

    g_object_set_data_full(G_OBJECT(window), DATA_KEY, options, on_window_destroyed);
    return options;
}

/*
 * export_widget_popover:
 * Take a menu the application is about to open in the window, and show it in
 * the panel instead.  Returns true when the popover was taken.
 */
static GHashTable *rejected_popovers = NULL;

static gboolean export_widget_popover(gpointer popover)
{
    gpointer window, button;
    WindowOptions *options;
    GMenu *menu;
    MenuEntry *entry;
    GWeakRef *ref;
    int count;

    if (session == NULL || gtk4.widget_get_root == NULL ||
        gtk4.widget_get_parent == NULL || gtk4.widget_activate == NULL)
        return FALSE;

    /* A program the settings leave alone opens its own popovers. */
    if (app_is_ignored())
        return FALSE;

    /* Popovers that are not menus (a date picker, a colour picker) are looked
     * at once and then left alone. */
    if (rejected_popovers == NULL)
        rejected_popovers = g_hash_table_new(NULL, NULL);
    if (g_hash_table_contains(rejected_popovers, popover))
        return FALSE;

    window = gtk4.widget_get_root(popover);
    if (window == NULL) {
        /* A popover that is not in the window's tree yet hangs off the widget
         * it belongs to. */
        gpointer parent = gtk4.widget_get_parent(popover);

        if (parent != NULL)
            window = gtk4.widget_get_root(parent);
    }
    if (window == NULL || !G_TYPE_CHECK_INSTANCE_TYPE(window, gtk4.window_get_type()))
        return FALSE;

    options = g_object_get_data(G_OBJECT(window), DATA_KEY);
    if (options == NULL) {
        options = create_options(window, TRUE);
        if (options == NULL)
            return FALSE;
    }

    /* The same popover is taken once; a second click on its button is caught
     * here, before another entry could be made. */
    {
        guint k;

        for (k = 0; options->menus != NULL && k < options->menus->len; k++) {
            MenuEntry *known = g_ptr_array_index(options->menus, k);
            GObject *known_popover;

            if (!known->widget_based)
                continue;
            known_popover = g_weak_ref_get(&known->popover);
            if (known_popover == G_OBJECT(popover)) {
                g_object_unref(known_popover);
                return TRUE;
            }
            if (known_popover != NULL)
                g_object_unref(known_popover);
        }
    }

    menu = g_menu_new();
    count = build_widget_menu(options, menu, popover, 0);
    debug("popover %s: %d item(s), score %d", G_OBJECT_TYPE_NAME(popover), count,
          model_score(G_MENU_MODEL(menu), 0));
    if (count < 2 || model_score(G_MENU_MODEL(menu), 0) < MIN_SCORE) {
        g_object_unref(menu);
        g_hash_table_add(rejected_popovers, popover);
        return FALSE;
    }

    entry = g_new0(MenuEntry, 1);
    entry->buttons = g_ptr_array_new_with_free_func(button_ref_free);
    entry->widget_based = TRUE;
    g_weak_ref_init(&entry->popover, popover);
    entry->signature = popover_widget_signature(popover, 0);
    entry->name = g_strdup("Options");
    button = gtk4.widget_get_parent(popover);
    ref = g_new0(GWeakRef, 1);
    g_weak_ref_init(ref, button);
    g_ptr_array_add(entry->buttons, ref);

    if (options->menus == NULL)
        options->menus = g_ptr_array_new_with_free_func(menu_entry_free);
    g_ptr_array_add(options->menus, entry);

    debug("popover menu taken: %d item(s)", count);
    inside_popup = TRUE;
    rebuild_menu(options);
    inside_popup = FALSE;
    register_options(options);
    return TRUE;
}

/*
 * gtk_popover_popup:
 * Interposed: every popover an application opens passes through here.
 *
 * A popover menu that came from a GtkMenuButton is exported by its button
 * already, so only a popover the application built for the moment (and left
 * without a model) is taken over, and it is kept from opening in the window.
 */
static void (*real_popover_popup)(gpointer) = NULL;
static gboolean popping = FALSE;

void gtk_popover_popup(gpointer popover);

void gtk_popover_popup(gpointer popover)
{
    gboolean taken = FALSE;

    if (real_popover_popup == NULL) {
        real_popover_popup = dlsym(RTLD_NEXT, "gtk_popover_popup");
        if (real_popover_popup == NULL) {
            /* Loaded after GTK rather than before it: ask GTK itself. */
            void *gtk = dlopen("libgtk-4.so.1", RTLD_LAZY | RTLD_NOLOAD);

            if (gtk != NULL)
                real_popover_popup = dlsym(gtk, "gtk_popover_popup");
        }
    }
    if (real_popover_popup == NULL)
        return;

    if (!popping && popover != NULL && session != NULL &&
        gtk4.popover_menu_get_type != NULL &&
        !G_TYPE_CHECK_INSTANCE_TYPE(popover, gtk4.popover_menu_get_type())) {
        popping = TRUE;
        taken = export_widget_popover(popover);
        popping = FALSE;
        /* Hiding the button has to wait until GTK is out of the popup. */
        inside_popup = FALSE;
    }

    if (!taken)
        real_popover_popup(popover);
}

static gboolean menus_equal(WindowOptions *options, GPtrArray *menus)
{
    guint i;

    if (options->menus == NULL || options->menus->len != menus->len)
        return FALSE;

    for (i = 0; i < menus->len; i++) {
        MenuEntry *old = g_ptr_array_index(options->menus, i);
        MenuEntry *fresh = g_ptr_array_index(menus, i);

        /* The signature carries the check states too, so a menu is rebuilt when
         * an entry is checked or unchecked in the application. */
        if (old->source != fresh->source ||
            old->signature != fresh->signature ||
            g_strcmp0(old->name, fresh->name) != 0)
            return FALSE;
    }

    return TRUE;
}

/*
 * sync_menus:
 * Follow the window's menu buttons.  The exported menus are rebuilt when a
 * button appears or disappears, points at another model, or gets another name;
 * the buttons themselves are followed on every pass, because a header bar can
 * be rebuilt without its menus changing.
 */
static gboolean sync_menus(WindowOptions *options)
{
    GPtrArray *menus = collect_menus(options->window, options);
    gboolean changed;

    if (menus->len == 0) {
        gboolean keep = FALSE;
        guint k;

        g_ptr_array_free(menus, TRUE);

        /* A window whose only menu was taken from a popover has no buttons to
         * follow; its menu has to stay. */
        for (k = 0; options->menus != NULL && k < options->menus->len; k++) {
            if (((MenuEntry *)g_ptr_array_index(options->menus, k))->widget_based) {
                keep = TRUE;
                break;
            }
        }
        return keep;
    }

    changed = !menus_equal(options, menus);

    /* Unchanged menus are not rebuilt, so the fresh entries have to inherit the
     * result of the last build; otherwise their buttons look unexported and are
     * shown again. */
    if (!changed && options->menus != NULL) {
        guint i;

        for (i = 0; i < menus->len; i++) {
            MenuEntry *old = g_ptr_array_index(options->menus, i);
            MenuEntry *fresh = g_ptr_array_index(menus, i);

            fresh->exported = old->exported;
        }
    }

    if (options->menus != NULL)
        g_ptr_array_free(options->menus, TRUE);
    options->menus = menus;

    if (changed)
        rebuild_menu(options);
    else
        update_button_visibility(options);

    return TRUE;
}

static gboolean pass(gpointer data)
{
    GApplication *app = g_application_get_default();
    GList *windows, *entry;

    (void)data;

    if (session == NULL)
        return G_SOURCE_CONTINUE;
    if (app == NULL || !G_TYPE_CHECK_INSTANCE_TYPE(app, gtk4.application_get_type()))
        return G_SOURCE_CONTINUE;

    /* GTK hands out its own list here: it is read, never freed or changed. */
    windows = gtk4.application_get_windows(app);
    if (windows == NULL)
        return G_SOURCE_CONTINUE;

    /* A program the settings leave alone keeps its menus: the buttons come
     * back and the registry forgets the window. */
    if (app_is_ignored()) {
        for (entry = windows; entry != NULL; entry = entry->next) {
            if (g_object_get_data(G_OBJECT(entry->data), DATA_KEY) != NULL)
                g_object_set_data(G_OBJECT(entry->data), DATA_KEY, NULL);
        }
        return G_SOURCE_CONTINUE;
    }

    for (entry = windows; entry != NULL; entry = entry->next) {
        WindowOptions *options = g_object_get_data(entry->data, DATA_KEY);

        if (options != NULL)
            options->seen = FALSE;
    }

    for (entry = windows; entry != NULL; entry = entry->next) {
        gpointer window = entry->data;
        WindowOptions *options;

        if (!G_TYPE_CHECK_INSTANCE_TYPE(window, gtk4.window_get_type()))
            continue;
        debug("pass window %p xid %u visible %d", window, window_xid(window),
              gtk4.widget_get_visible(window));
        if (!gtk4.widget_get_visible(window))
            continue;

        options = g_object_get_data(window, DATA_KEY);
        if (options == NULL) {
            options = create_options(window, FALSE);
        } else if (!sync_menus(options)) {
            g_object_set_data(G_OBJECT(window), DATA_KEY, NULL);
            options = NULL;
        }

        if (options != NULL) {
            options->seen = TRUE;

            /* The registry is a table keyed by window id, so registering an
             * entry it already has is harmless.  This is what recovers the
             * menu after an applet reload the sandbox never heard about. */
            if (options->registered && options->registered_at != 0 &&
                g_get_monotonic_time() - options->registered_at >
                    REGISTER_REFRESH_US) {
                options->registered = FALSE;
                options->attempts = 0;
            }

            /* An application can show a button again (a rebuilt header bar);
             * the panel still has its menus, so hide it again. */
            if (options->registered)
                update_button_visibility(options);
            register_options(options);
        }
    }

    /* Windows that are gone (or hidden) give their menu up again. */
    for (entry = windows; entry != NULL; entry = entry->next) {
        WindowOptions *options = g_object_get_data(entry->data, DATA_KEY);

        if (options != NULL && !options->seen)
            g_object_set_data(G_OBJECT(entry->data), DATA_KEY, NULL);
    }

    return G_SOURCE_CONTINUE;
}

/* --------------------------------------------------------------------- */
/* Entry point                                                           */
/* --------------------------------------------------------------------- */

static gboolean symbols_ready(void *gtk)
{
    gtk4.application_get_type = dlsym(gtk, "gtk_application_get_type");
    gtk4.application_get_windows = dlsym(gtk, "gtk_application_get_windows");
    gtk4.window_get_type = dlsym(gtk, "gtk_window_get_type");
    gtk4.window_get_application = dlsym(gtk, "gtk_window_get_application");
    gtk4.menu_button_get_type = dlsym(gtk, "gtk_menu_button_get_type");
    gtk4.menu_button_get_menu_model = dlsym(gtk, "gtk_menu_button_get_menu_model");
    gtk4.menu_button_get_popover = dlsym(gtk, "gtk_menu_button_get_popover");
    gtk4.popover_menu_get_type = dlsym(gtk, "gtk_popover_menu_get_type");
    gtk4.popover_menu_get_menu_model = dlsym(gtk, "gtk_popover_menu_get_menu_model");
    gtk4.widget_get_first_child = dlsym(gtk, "gtk_widget_get_first_child");
    gtk4.widget_get_next_sibling = dlsym(gtk, "gtk_widget_get_next_sibling");
    gtk4.widget_get_visible = dlsym(gtk, "gtk_widget_get_visible");
    gtk4.widget_set_visible = dlsym(gtk, "gtk_widget_set_visible");
    gtk4.native_get_surface = dlsym(gtk, "gtk_native_get_surface");
    gtk4.x11_surface_get_xid = dlsym(gtk, "gdk_x11_surface_get_xid");
    gtk4.widget_activate_action_variant =
        dlsym(gtk, "gtk_widget_activate_action_variant");
    gtk4.widget_get_mapped = dlsym(gtk, "gtk_widget_get_mapped");
    gtk4.widget_get_root = dlsym(gtk, "gtk_widget_get_root");
    gtk4.widget_get_parent = dlsym(gtk, "gtk_widget_get_parent");
    gtk4.widget_activate = dlsym(gtk, "gtk_widget_activate");
    gtk4.label_get_type = dlsym(gtk, "gtk_label_get_type");
    gtk4.label_get_label = dlsym(gtk, "gtk_label_get_label");
    gtk4.separator_get_type = dlsym(gtk, "gtk_separator_get_type");


    return gtk4.application_get_type && gtk4.application_get_windows &&
           gtk4.window_get_type && gtk4.menu_button_get_type &&
           gtk4.menu_button_get_menu_model && gtk4.menu_button_get_popover &&
           gtk4.popover_menu_get_type && gtk4.popover_menu_get_menu_model &&
           gtk4.widget_get_first_child && gtk4.widget_get_next_sibling &&
           gtk4.widget_get_visible && gtk4.widget_set_visible &&
           gtk4.widget_activate_action_variant;
}

/*
 * start:
 * Take over the process's menus, once GTK4 is there.
 *
 * Only a process that loaded GTK4 has anything for this library to do.
 * dlopen with RTLD_NOLOAD reports it without loading it.  A process that is
 * linked against GTK4 has it loaded before the preload's constructor runs, but
 * an interpreter that loads GTK later (a GJS application, such as Characters,
 * loads it with its imports) has not: the caller retries until it does.
 */
static gboolean start(void)
{
    GError *error = NULL;
    void *gtk;

    if (session != NULL)
        return TRUE;

    gtk = dlopen("libgtk-4.so.1", RTLD_NOLOAD | RTLD_LAZY);
    if (gtk == NULL)
        return FALSE;
    if (!symbols_ready(gtk))
        return FALSE;

    session = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (session == NULL) {
        debug("no session bus: %s", error != NULL ? error->message : "?");
        if (error != NULL)
            g_error_free(error);
        return FALSE;
    }
    debug("started, gtk %p", gtk);

    g_dbus_connection_signal_subscribe(
        session, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        "/org/freedesktop/DBus", OPTIONS_SERVICE, G_DBUS_SIGNAL_FLAGS_NONE,
        on_registry_owner_changed, NULL, NULL);

    pass(NULL);
    g_timeout_add(1000, pass, NULL);
    return TRUE;
}

/* How often, and how long, a process that has not loaded GTK4 yet is checked. */
#define START_RETRY_MS 250
#define START_RETRIES 480

static guint start_attempts = 0;

static gboolean retry_start(gpointer data)
{
    (void)data;

    if (start())
        return G_SOURCE_REMOVE;

    start_attempts++;
    return start_attempts < START_RETRIES ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

__attribute__((constructor)) static void globalmenu_gtk4_load(void)
{
    if (!start())
        g_timeout_add(START_RETRY_MS, retry_start, NULL);
}
