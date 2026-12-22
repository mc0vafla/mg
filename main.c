#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <gst/gst.h>
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    GtkWidget *window;
    GtkWidget *canvas_area;
    GtkWidget *anim_image;
    GtkWidget *video_area;

    GMutex lock;
    GThread *load_thread;
    guint idle_id;
    guint bus_watch_id;

    cairo_surface_t *cached_surface;
    GdkPixbuf *pending_pixbuf;
    GdkPixbufAnimation *anim;
    int orig_w;
    int orig_h;
    gboolean is_anim;
    gboolean is_video;
    gboolean closing;

    int win_w;
    int win_h;
    double zoom;
    double pan_x;
    double pan_y;

    gboolean dragging;
    double drag_last_x;
    double drag_last_y;
    GdkCursor *grab_cursor;

    GstElement *pipeline;
} App;

typedef struct {
    App *app;
    char *path;
} LoadJob;

static inline gboolean is_webm(const char *path) {
    const char *ext = strrchr(path, '.');
    return ext && g_ascii_strcasecmp(ext, ".webm") == 0;
}

static inline double compute_fit_scale(int orig_w, int orig_h, int area_w, int area_h) {
    if (orig_w <= 0 || orig_h <= 0 || area_w <= 1 || area_h <= 1) return 1.0;
    double rw = (double)area_w / orig_w;
    double rh = (double)area_h / orig_h;
    double s = (rw < rh) ? rw : rh;
    return (s > 1.0) ? 1.0 : s;
}

static inline void get_area_size_locked(App *app, GtkWidget *widget, int *out_w, int *out_h) {
    int w = widget ? gtk_widget_get_allocated_width(widget) : app->win_w;
    int h = widget ? gtk_widget_get_allocated_height(widget) : app->win_h;
    *out_w = (w > 1) ? w : app->win_w;
    *out_h = (h > 1) ? h : app->win_h;
}

static inline double compute_scale_locked(const App *app, int area_w, int area_h) {
    if (app->orig_w <= 0 || app->orig_h <= 0) return 1.0;
    if (app->zoom > 0.0) return app->zoom;
    return compute_fit_scale(app->orig_w, app->orig_h, area_w, area_h);
}

static inline void clamp_pan_locked(App *app, int area_w, int area_h, double scale) {
    if (app->orig_w <= 0 || app->orig_h <= 0) return;

    double disp_w = app->orig_w * scale;
    double disp_h = app->orig_h * scale;

    double margin_x = (disp_w > 128.0) ? (disp_w * 0.5 - 64.0) : (disp_w * 0.5);
    if (margin_x < 0.0) margin_x = 0.0;
    double max_x = area_w * 0.5 + margin_x;
    if (app->pan_x < -max_x) app->pan_x = -max_x;
    else if (app->pan_x > max_x) app->pan_x = max_x;

    double margin_y = (disp_h > 128.0) ? (disp_h * 0.5 - 64.0) : (disp_h * 0.5);
    if (margin_y < 0.0) margin_y = 0.0;
    double max_y = area_h * 0.5 + margin_y;
    if (app->pan_y < -max_y) app->pan_y = -max_y;
    else if (app->pan_y > max_y) app->pan_y = max_y;
}

static void set_drag_cursor(App *app, gboolean grabbing) {
    if (!app->window) return;
    GdkWindow *gdk_win = gtk_widget_get_window(app->window);
    if (!gdk_win) return;

    if (grabbing) {
        if (!app->grab_cursor) {
            app->grab_cursor = gdk_cursor_new_from_name(gdk_window_get_display(gdk_win), "grabbing");
        }
        gdk_window_set_cursor(gdk_win, app->grab_cursor);
    } else {
        gdk_window_set_cursor(gdk_win, NULL);
    }
}

static inline void redraw_canvas(App *app) {
    if (!app->closing && app->canvas_area) {
        gtk_widget_queue_draw(app->canvas_area);
    }
}

static gboolean on_canvas_draw(GtkWidget *widget, cairo_t *cr, App *app) {
    int area_w = gtk_widget_get_allocated_width(widget);
    int area_h = gtk_widget_get_allocated_height(widget);

    cairo_set_source_rgb(cr, 0.1098, 0.1294, 0.1412);
    cairo_paint(cr);

    g_mutex_lock(&app->lock);
    if (area_w <= 1) area_w = app->win_w;
    if (area_h <= 1) area_h = app->win_h;
    if (app->closing || !app->cached_surface) {
        g_mutex_unlock(&app->lock);
        return TRUE;
    }
    cairo_surface_t *surf = cairo_surface_reference(app->cached_surface);
    int ow = app->orig_w;
    int oh = app->orig_h;
    double scale = compute_scale_locked(app, area_w, area_h);
    clamp_pan_locked(app, area_w, area_h, scale);
    double pan_x = app->pan_x;
    double pan_y = app->pan_y;
    g_mutex_unlock(&app->lock);

    double disp_w = ow * scale;
    double disp_h = oh * scale;
    double x = round((area_w - disp_w) * 0.5 + pan_x);
    double y = round((area_h - disp_h) * 0.5 + pan_y);

    cairo_save(cr);
    cairo_translate(cr, x, y);
    if (fabs(scale - 1.0) >= 1e-6) {
        cairo_scale(cr, scale, scale);
    }
    cairo_rectangle(cr, 0.0, 0.0, ow, oh);
    cairo_clip(cr);

    cairo_set_source_surface(cr, surf, 0.0, 0.0);
    cairo_pattern_t *pat = cairo_get_source(cr);
    if (pat) {
        cairo_pattern_set_filter(pat, fabs(scale - 1.0) < 1e-6 ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_BILINEAR);
        cairo_pattern_set_extend(pat, CAIRO_EXTEND_NONE);
    }

    cairo_paint(cr);
    cairo_restore(cr);

    cairo_surface_destroy(surf);
    return TRUE;
}

static void apply_zoom_at_locked(App *app, double new_zoom, double focus_x, double focus_y, int area_w, int area_h, gboolean *changed) {
    double old_zoom = app->zoom;
    double old_px = app->pan_x;
    double old_py = app->pan_y;

    if (new_zoom <= 0.0) {
        app->zoom = 0.0;
        app->pan_x = 0.0;
        app->pan_y = 0.0;
    } else {
        if (new_zoom < 0.05) new_zoom = 0.05;
        if (new_zoom > 32.0) new_zoom = 32.0;

        double old_scale = compute_scale_locked(app, area_w, area_h);
        double old_left = (area_w - app->orig_w * old_scale) * 0.5 + app->pan_x;
        double old_top = (area_h - app->orig_h * old_scale) * 0.5 + app->pan_y;

        double img_x = (focus_x - old_left) / old_scale;
        double img_y = (focus_y - old_top) / old_scale;

        double new_left = focus_x - img_x * new_zoom;
        double new_top = focus_y - img_y * new_zoom;

        app->zoom = new_zoom;
        app->pan_x = new_left - (area_w - app->orig_w * new_zoom) * 0.5;
        app->pan_y = new_top - (area_h - app->orig_h * new_zoom) * 0.5;
        clamp_pan_locked(app, area_w, area_h, new_zoom);
    }

    *changed = (app->zoom != old_zoom || app->pan_x != old_px || app->pan_y != old_py);
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

static gboolean on_image_loaded_ui(gpointer user_data) {
    App *app = user_data;

    g_mutex_lock(&app->lock);
    app->idle_id = 0;
    gboolean closing = app->closing;
    gboolean is_anim = app->is_anim;
    GdkPixbufAnimation *anim = app->anim ? g_object_ref(app->anim) : NULL;
    GdkPixbuf *pending = app->pending_pixbuf;
    app->pending_pixbuf = NULL;
    int ow = app->orig_w;
    int oh = app->orig_h;
    g_mutex_unlock(&app->lock);

    if (!closing) {
        if (is_anim && anim) {
            if (app->canvas_area) {
                gtk_widget_hide(app->canvas_area);
            }
            app->anim_image = gtk_image_new_from_animation(anim);
            gtk_container_add(GTK_CONTAINER(app->window), app->anim_image);
            int aw = gdk_pixbuf_animation_get_width(anim);
            int ah = gdk_pixbuf_animation_get_height(anim);
            gtk_window_resize(GTK_WINDOW(app->window),
                aw > 1920 ? 1920 : (aw < 200 ? 200 : aw),
                ah > 1080 ? 1080 : (ah < 200 ? 200 : ah));
            gtk_widget_show_all(app->window);
        } else if (pending) {
            GdkWindow *gdk_win = app->window ? gtk_widget_get_window(app->window) : NULL;
            cairo_surface_t *surf = gdk_cairo_surface_create_from_pixbuf(pending, 1, gdk_win);
            g_object_unref(pending);
            pending = NULL;

            int dw = ow > 1280 ? 1280 : (ow < 200 ? 200 : ow);
            int dh = oh > 720 ? 720 : (oh < 200 ? 200 : oh);

            g_mutex_lock(&app->lock);
            if (app->cached_surface) cairo_surface_destroy(app->cached_surface);
            app->cached_surface = surf;
            app->win_w = dw;
            app->win_h = dh;
            g_mutex_unlock(&app->lock);

            gtk_window_resize(GTK_WINDOW(app->window), dw, dh);
            redraw_canvas(app);
        }
    }

    if (anim) g_object_unref(anim);
    if (pending) g_object_unref(pending);
    return G_SOURCE_REMOVE;
}

static gpointer load_worker_thread(gpointer user_data) {
    LoadJob *job = user_data;
    App *app = job->app;
    GError *err = NULL;

    GdkPixbufAnimation *anim = gdk_pixbuf_animation_new_from_file(job->path, &err);
    g_free(job->path);
    g_free(job);

    if (!anim) {
        g_printerr("Load error: %s\n", err ? err->message : "unknown error");
        if (err) g_error_free(err);
        return NULL;
    }

    gboolean is_static = gdk_pixbuf_animation_is_static_image(anim);
    GdkPixbuf *orig = is_static ? g_object_ref(gdk_pixbuf_animation_get_static_image(anim)) : NULL;
    int ow = 0;
    int oh = 0;
    if (orig) {
        ow = gdk_pixbuf_get_width(orig);
        oh = gdk_pixbuf_get_height(orig);
    }

    g_mutex_lock(&app->lock);
    if (app->closing) {
        g_mutex_unlock(&app->lock);
        if (orig) g_object_unref(orig);
        g_object_unref(anim);
        return NULL;
    }

    app->is_anim = !is_static;
    app->orig_w = ow;
    app->orig_h = oh;
    if (is_static) {
        app->pending_pixbuf = orig;
        g_object_unref(anim);
    } else {
        app->anim = anim;
    }
    app->idle_id = g_idle_add(on_image_loaded_ui, app);
    g_mutex_unlock(&app->lock);

    return NULL;
}

#pragma GCC diagnostic pop

static gboolean on_configure(GtkWidget *widget, GdkEventConfigure *event, App *app) {
    (void)widget;
    g_mutex_lock(&app->lock);
    app->win_w = event->width;
    app->win_h = event->height;
    g_mutex_unlock(&app->lock);
    return FALSE;
}

static gboolean on_scroll(GtkWidget *widget, GdkEventScroll *event, App *app) {
    (void)widget;
    if (app->is_video || app->is_anim) return FALSE;

    gboolean changed = FALSE;
    g_mutex_lock(&app->lock);
    if (!app->cached_surface) {
        g_mutex_unlock(&app->lock);
        return FALSE;
    }
    int area_w = 0, area_h = 0;
    get_area_size_locked(app, app->canvas_area, &area_w, &area_h);
    double cur = compute_scale_locked(app, area_w, area_h);
    double factor = 1.15;
    double next = cur;

    if (event->direction == GDK_SCROLL_UP) {
        next = cur * factor;
    } else if (event->direction == GDK_SCROLL_DOWN) {
        next = cur / factor;
    } else if (event->direction == GDK_SCROLL_SMOOTH) {
        double dx = 0.0, dy = 0.0;
        gdk_event_get_scroll_deltas((GdkEvent *)event, &dx, &dy);
        if (dy == -1.0) next = cur * factor;
        else if (dy == 1.0) next = cur / factor;
        else if (dy < 0.0) next = cur * pow(factor, -dy);
        else if (dy > 0.0) next = cur / pow(factor, dy);
    }

    if (next != cur) {
        apply_zoom_at_locked(app, next, event->x, event->y, area_w, area_h, &changed);
    }
    g_mutex_unlock(&app->lock);

    if (changed) redraw_canvas(app);
    return TRUE;
}

static gboolean on_button_press(GtkWidget *widget, GdkEventButton *event, App *app) {
    (void)widget;
    if (event->button == 1 && !app->is_video && !app->is_anim) {
        app->dragging = TRUE;
        app->drag_last_x = event->x;
        app->drag_last_y = event->y;
        set_drag_cursor(app, TRUE);
        return TRUE;
    }
    return FALSE;
}

static gboolean on_button_release(GtkWidget *widget, GdkEventButton *event, App *app) {
    (void)widget;
    if (event->button == 1) {
        if (app->dragging) {
            app->dragging = FALSE;
            set_drag_cursor(app, FALSE);
        }
        return TRUE;
    }
    return FALSE;
}

static gboolean on_motion_notify(GtkWidget *widget, GdkEventMotion *event, App *app) {
    (void)widget;
    if (!app->dragging || app->is_video || app->is_anim) return FALSE;

    double dx = event->x - app->drag_last_x;
    double dy = event->y - app->drag_last_y;
    app->drag_last_x = event->x;
    app->drag_last_y = event->y;
    if (dx == 0.0 && dy == 0.0) return TRUE;

    g_mutex_lock(&app->lock);
    int area_w = 0, area_h = 0;
    get_area_size_locked(app, app->canvas_area, &area_w, &area_h);
    double scale = compute_scale_locked(app, area_w, area_h);
    double old_px = app->pan_x;
    double old_py = app->pan_y;
    app->pan_x += dx;
    app->pan_y += dy;
    clamp_pan_locked(app, area_w, area_h, scale);
    gboolean changed = (app->pan_x != old_px || app->pan_y != old_py);
    g_mutex_unlock(&app->lock);

    if (changed) redraw_canvas(app);
    return TRUE;
}

static gboolean on_key_press(GtkWidget *widget, GdkEventKey *event, App *app) {
    (void)widget;
    if (event->keyval == GDK_KEY_Escape || event->keyval == GDK_KEY_q) {
        gtk_main_quit();
        return TRUE;
    }

    if (app->is_video && event->keyval == GDK_KEY_space && app->pipeline) {
        GstState state;
        gst_element_get_state(app->pipeline, &state, NULL, 0);
        gst_element_set_state(app->pipeline,
            state == GST_STATE_PLAYING ? GST_STATE_PAUSED : GST_STATE_PLAYING);
        return TRUE;
    }

    if (!app->is_video && !app->is_anim) {
        double target = -1.0;
        if (event->keyval == GDK_KEY_plus || event->keyval == GDK_KEY_equal || event->keyval == GDK_KEY_KP_Add) {
            target = 1.2;
        } else if (event->keyval == GDK_KEY_minus || event->keyval == GDK_KEY_KP_Subtract) {
            target = 1.0 / 1.2;
        } else if (event->keyval == GDK_KEY_0 || event->keyval == GDK_KEY_r) {
            target = 0.0;
        } else {
            return FALSE;
        }

        gboolean changed = FALSE;
        g_mutex_lock(&app->lock);
        if (app->cached_surface) {
            int area_w = 0, area_h = 0;
            get_area_size_locked(app, app->canvas_area, &area_w, &area_h);
            double new_zoom = (target == 0.0) ? 0.0 : compute_scale_locked(app, area_w, area_h) * target;
            apply_zoom_at_locked(app, new_zoom, area_w * 0.5, area_h * 0.5, area_w, area_h, &changed);
        }
        g_mutex_unlock(&app->lock);

        if (changed) redraw_canvas(app);
        return TRUE;
    }

    return FALSE;
}

static gboolean on_bus_message(GstBus *bus, GstMessage *msg, App *app) {
    (void)bus;
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS && app->pipeline) {
        gst_element_seek_simple(app->pipeline, GST_FORMAT_TIME,
            GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, 0);
    }
    return TRUE;
}

static void setup_video(App *app, const char *path) {
    GstElement *pipeline = gst_element_factory_make("playbin", "player");
    GstElement *sink = gst_element_factory_make("gtksink", "sink");

    if (!pipeline || !sink) {
        g_printerr("Failed to initialize GStreamer (gst-plugins-good/base required)\n");
        if (pipeline) gst_object_unref(pipeline);
        if (sink) gst_object_unref(sink);
        return;
    }

    char *uri = g_filename_to_uri(path, NULL, NULL);
    if (!uri) {
        gst_object_unref(pipeline);
        gst_object_unref(sink);
        return;
    }

    app->pipeline = pipeline;
    g_object_get(sink, "widget", &app->video_area, NULL);
    g_object_set(app->pipeline, "uri", uri, "video-sink", sink, NULL);
    g_free(uri);

    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(app->pipeline));
    app->bus_watch_id = gst_bus_add_watch(bus, (GstBusFunc)on_bus_message, app);
    gst_object_unref(bus);

    if (app->video_area) {
        gtk_container_add(GTK_CONTAINER(app->window), app->video_area);
        g_object_unref(app->video_area);
    }
    gst_element_set_state(app->pipeline, GST_STATE_PLAYING);
}

static void setup_image_async(App *app, const char *path) {
    app->canvas_area = gtk_drawing_area_new();
    gtk_widget_add_events(app->canvas_area,
        GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK |
        GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
        GDK_POINTER_MOTION_MASK);

    g_signal_connect(app->canvas_area, "draw", G_CALLBACK(on_canvas_draw), app);
    g_signal_connect(app->canvas_area, "scroll-event", G_CALLBACK(on_scroll), app);
    g_signal_connect(app->canvas_area, "button-press-event", G_CALLBACK(on_button_press), app);
    g_signal_connect(app->canvas_area, "button-release-event", G_CALLBACK(on_button_release), app);
    g_signal_connect(app->canvas_area, "motion-notify-event", G_CALLBACK(on_motion_notify), app);
    gtk_container_add(GTK_CONTAINER(app->window), app->canvas_area);

    LoadJob *job = g_new0(LoadJob, 1);
    job->app = app;
    job->path = g_strdup(path);

    app->load_thread = g_thread_try_new("mg-load", load_worker_thread, job, NULL);
    if (!app->load_thread) {
        load_worker_thread(job);
    }
}

int main(int argc, char *argv[]) {
    setlocale(LC_ALL, "");

    if (argc < 2) {
        g_printerr("Usage: %s <file>\n", argv[0]);
        return 1;
    }

    char *abs_path = realpath(argv[1], NULL);
    if (!abs_path) {
        perror("realpath");
        return 1;
    }

    gboolean is_video = is_webm(abs_path);
    gtk_init(&argc, &argv);
    if (is_video) {
        gst_init(&argc, &argv);
    }

    App app = {0};
    g_mutex_init(&app.lock);
    app.win_w = 800;
    app.win_h = 600;
    app.is_video = is_video;

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), argv[1]);
    gtk_window_set_default_size(GTK_WINDOW(app.window), app.win_w, app.win_h);

    gtk_widget_add_events(app.window,
        GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK |
        GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
        GDK_POINTER_MOTION_MASK);

    GtkCssProvider *css = gtk_css_provider_new();
    static const char *theme_css =
        "* {  font-family: 'Departure Mono', monospace;  font-weight: 700;}"
        "window, dialog, messagedialog, .background {"
        "  background-color: #1c2124;"
        "  color: #dcd5c9;"
        "  border: none;"
        "  border-radius: 0px;"
        "}"
        "menu, .menu, .csd menu, popover, .popover {"
        "  background-color: #23292d;"
        "  color: #dcd5c9;"
        "  border: 1px solid #374047;"
        "  border-radius: 8px;"
        "  padding: 4px;"
        "}"
        "menuitem, modelbutton {"
        "  color: #dcd5c9;"
        "  border-radius: 5px;"
        "  padding: 5px 10px;"
        "}"
        "menuitem:hover, modelbutton:hover {"
        "  background-color: #3b2c2b;"
        "  color: #f3ece2;"
        "}"
        "button {"
        "  background-color: #2b3338;"
        "  background-image: none;"
        "  color: #dcd5c9;"
        "  border: 1px solid #374047;"
        "  border-radius: 6px;"
        "  box-shadow: none;"
        "}"
        "button:hover {"
        "  background-color: #332e2e;"
        "  border-color: #b46a6a;"
        "  color: #f0ebe2;"
        "}"
        "button:active, button:checked {"
        "  background-color: #3b2c2b;"
        "  border-color: #d87a7a;"
        "  color: #f3ece2;"
        "}"
        "scrollbar, scrollbar trough {"
        "  background-color: transparent;"
        "  border: none;"
        "}"
        "scrollbar slider {"
        "  background-color: #424c54;"
        "  border-radius: 999px;"
        "  min-width: 6px;"
        "  min-height: 6px;"
        "  margin: 2px;"
        "}"
        "scrollbar slider:hover {"
        "  background-color: #b46a6a;"
        "}"
        "scrollbar slider:active {"
        "  background-color: #d87a7a;"
        "}"
        "tooltip, tooltip.background {"
        "  background-color: #23292d;"
        "  color: #dcd5c9;"
        "  border: 1px solid #374047;"
        "  border-radius: 6px;"
        "}"
        "headerbar, .titlebar {  background-color: #23292d;  background-image: none;  color: #dcd5c9;  border-bottom: 1px solid #374047;  box-shadow: none;}"
        "headerbar button.titlebutton, .titlebar button.titlebutton {  background-color: transparent;  background-image: none;  border: none;  border-radius: 999px;  box-shadow: none;  color: #dcd5c9;  min-width: 24px;  min-height: 24px;  padding: 0px;  margin: 0px 2px;}"
        "headerbar button.titlebutton:hover, .titlebar button.titlebutton:hover {  background-color: #343d44;  border: none;  color: #f2f4f8;}"
        "headerbar button.titlebutton.close, .titlebar button.titlebutton.close {  color: #dcd5c9;  background-color: transparent;  border: none;}"
        "headerbar button.titlebutton.close:hover, .titlebar button.titlebutton.close:hover {  background-color: #d87a7a;  color: #1c2124;}"
        "headerbar button.titlebutton image, .titlebar button.titlebutton image {  color: inherit;  -gtk-icon-shadow: none;}";
    gtk_css_provider_load_from_data(css, theme_css, -1, NULL);
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(), GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION
    );
    g_object_unref(css);

    g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    g_signal_connect(app.window, "key-press-event", G_CALLBACK(on_key_press), &app);
    g_signal_connect(app.window, "configure-event", G_CALLBACK(on_configure), &app);
    g_signal_connect(app.window, "scroll-event", G_CALLBACK(on_scroll), &app);
    g_signal_connect(app.window, "button-press-event", G_CALLBACK(on_button_press), &app);
    g_signal_connect(app.window, "button-release-event", G_CALLBACK(on_button_release), &app);
    g_signal_connect(app.window, "motion-notify-event", G_CALLBACK(on_motion_notify), &app);

    if (app.is_video) {
        setup_video(&app, abs_path);
    } else {
        setup_image_async(&app, abs_path);
    }

    gtk_widget_show_all(app.window);
    gtk_main();

    g_mutex_lock(&app.lock);
    app.closing = TRUE;
    guint idle_id = app.idle_id;
    app.idle_id = 0;
    g_mutex_unlock(&app.lock);

    if (idle_id) g_source_remove(idle_id);
    if (app.load_thread) {
        g_thread_join(app.load_thread);
        app.load_thread = NULL;
    }
    if (app.bus_watch_id) {
        g_source_remove(app.bus_watch_id);
        app.bus_watch_id = 0;
    }
    if (app.pipeline) {
        gst_element_set_state(app.pipeline, GST_STATE_NULL);
        gst_object_unref(app.pipeline);
    }
    if (app.grab_cursor) g_object_unref(app.grab_cursor);
    if (app.cached_surface) cairo_surface_destroy(app.cached_surface);
    if (app.pending_pixbuf) g_object_unref(app.pending_pixbuf);
    if (app.anim) g_object_unref(app.anim);
    g_mutex_clear(&app.lock);
    free(abs_path);

    return 0;
}