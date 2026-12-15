/*
 * gui.c - GTK 3 desktop client for a single event.
 *
 * All socket I/O runs on one network thread so the window never freezes. The
 * UI thread hands it jobs through a queue and receives results through
 * g_idle_add(). Reliability follows the CLI: heartbeat while idle, reconnect
 * with 1/2/4 s backoff, log in again and reload orders, never resend a BOOK.
 *
 *   ./build/gui [-h host] [-p port] [-u user] [-w password]
 */
#include "logger.h"
#include "netutil.h"
#include "protocol.h"
#include "security.h"

#include <gtk/gtk.h>
#include <getopt.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EVENT_ID     1u
#define TICK_MS      1000
#define HEARTBEAT_MS 5000
#define IO_MS        5000
#define MAX_RETRY    5
#define MAX_ORDERS   32

typedef enum {
    J_LOGIN, J_LOGOUT, J_QUERY, J_BOOK, J_CANCEL, J_HEARTBEAT, J_QUIT
} job_kind_t;

typedef struct {
    job_kind_t kind;
    uint32_t   order_id;
    char       host[64];
    uint16_t   port;
    char       user[CTP_MAX_USERNAME + 1];
    char       pass[CTP_MAX_PASSWORD + 1];
} job_t;

typedef enum { R_LOG, R_CONN, R_STOCK, R_ORDERS, R_DONE } res_kind_t;
typedef enum { ST_OFF, ST_BUSY, ST_ON } conn_level_t;

typedef struct {
    uint32_t id, event, state;
} order_t;

typedef struct {
    res_kind_t   kind;
    char         text[160];
    conn_level_t level;                  /* R_CONN */
    uint32_t     remaining, total;       /* R_STOCK */
    unsigned     norders;                /* R_ORDERS */
    order_t      orders[MAX_ORDERS];
} result_t;

static GAsyncQueue *g_jobs;
static gint         g_quitting;

/* ---- Network thread: the only code that touches the socket ---- */

static int      n_fd = -1;
static int      n_logged_in;
static int      n_reconnecting;
static uint32_t n_rid;
static char     n_host[64];
static uint16_t n_port;
static char     n_user[CTP_MAX_USERNAME + 1];
static char     n_pass[CTP_MAX_PASSWORD + 1];   /* for re-login only; never logged */

static gboolean ui_apply(gpointer p);

static void post(result_t *r)
{
    g_idle_add(ui_apply, r);
}

static void post_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void post_log(const char *fmt, ...)
{
    result_t *r = g_new0(result_t, 1);
    va_list ap;
    r->kind = R_LOG;
    va_start(ap, fmt);
    g_vsnprintf(r->text, sizeof(r->text), fmt, ap);
    va_end(ap);
    post(r);
}

static void post_conn(conn_level_t level, const char *text)
{
    result_t *r = g_new0(result_t, 1);
    r->kind = R_CONN;
    r->level = level;
    g_strlcpy(r->text, text, sizeof(r->text));
    post(r);
}

static uint32_t next_rid(void)
{
    if (++n_rid == 0)
        n_rid = 1;
    return n_rid;
}

static void net_close(void)
{
    if (n_fd >= 0)
        close(n_fd);
    n_fd = -1;
    n_logged_in = 0;
}

static void net_forget_user(void)
{
    n_user[0] = '\0';
    memset(n_pass, 0, sizeof(n_pass));
}

/* Connects if needed and logs in with the saved account.
 * Returns 0 on success, -1 on a network error, -2 if the server refused. */
static int net_login(void)
{
    if (n_fd < 0) {
        n_fd = nu_connect_tcp(n_host, n_port, 3000);
        if (n_fd < 0)
            return -1;
        nu_set_timeouts(n_fd, IO_MS, IO_MS);
    }
    uint16_t st = CTP_ST_INTERNAL;
    int rc = security_client_login(n_fd, next_rid(), n_user, n_pass, &st, NULL);
    if (rc != NU_OK) {
        net_close();
        return -1;
    }
    if (st != CTP_ST_OK) {
        post_log("Login failed: %s", ctp_status_name(st));
        net_close();
        return -2;
    }
    n_logged_in = 1;
    return 0;
}

static void net_load(void);

static void net_reconnect(const char *why)
{
    static const int backoff_s[] = { 1, 2, 4 };   /* last value repeats */
    char msg[96];

    net_close();
    post_log("Connection lost (%s)", why);
    n_reconnecting = 1;
    for (int i = 0; i < MAX_RETRY && !g_atomic_int_get(&g_quitting); i++) {
        int delay = backoff_s[i < 3 ? i : 2];
        snprintf(msg, sizeof(msg), "Reconnecting in %d s (attempt %d/%d)", delay, i + 1, MAX_RETRY);
        post_conn(ST_BUSY, msg);
        for (int t = 0; t < delay * 10 && !g_atomic_int_get(&g_quitting); t++)
            g_usleep(100 * 1000);

        int rc = net_login();
        if (rc == 0) {
            post_log("Reconnected as %s; reloading orders", n_user);
            net_load();
            if (n_fd < 0) {   /* net_call() only closes the link while reconnecting */
                post_log("Connection dropped again while reloading");
                continue;
            }
            snprintf(msg, sizeof(msg), "Connected as %s", n_user);
            post_conn(ST_ON, msg);
            n_reconnecting = 0;
            return;
        }
        if (rc == -2)
            break;
    }
    n_reconnecting = 0;
    if (!g_atomic_int_get(&g_quitting))
        post_log("Gave up reconnecting; log in again to retry");
    net_forget_user();
    post_conn(ST_OFF, "Disconnected");
}

/* Sends one request. On failure it reconnects but never resends. */
static int net_call(uint8_t op, const void *body, size_t len, uint16_t *st,
                    uint8_t *out, size_t cap, size_t *out_len)
{
    if (n_fd < 0)
        return -1;
    int rc = ctp_call(n_fd, op, next_rid(), body, len, st, out, cap, out_len);
    if (rc == NU_OK)
        return 0;
    if (op == CTP_OP_BOOK)
        post_log("No reply to BOOK (%s): check My orders before booking again", nu_strerror(rc));
    if (n_reconnecting)
        net_close();
    else
        net_reconnect(nu_strerror(rc));
    return -1;
}

static void net_query(void)
{
    uint8_t body[4], out[16];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, EVENT_ID);
    if (net_call(CTP_OP_QUERY, body, sizeof(body), &st, out, sizeof(out), &n) != 0)
        return;
    if (st != CTP_ST_OK || n < 12) {
        post_log("Query: %s", ctp_status_name(st));
        return;
    }
    result_t *r = g_new0(result_t, 1);
    r->kind = R_STOCK;
    r->remaining = ctp_get_u32(out + 4);
    r->total = ctp_get_u32(out + 8);
    post(r);
}

static void net_orders(void)
{
    uint8_t body[4], out[CTP_MAX_BODY];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, EVENT_ID);
    if (net_call(CTP_OP_ORDER, body, sizeof(body), &st, out, sizeof(out), &n) != 0)
        return;
    if (st != CTP_ST_OK || n < 4) {
        post_log("Order list: %s", ctp_status_name(st));
        return;
    }
    result_t *r = g_new0(result_t, 1);
    uint32_t cnt = ctp_get_u32(out);
    r->kind = R_ORDERS;
    for (uint32_t i = 0; i < cnt && i < MAX_ORDERS && 4 + (i + 1) * 12 <= n; i++) {
        const uint8_t *e = out + 4 + i * 12;
        r->orders[i] = (order_t){ ctp_get_u32(e), ctp_get_u32(e + 4), ctp_get_u32(e + 8) };
        r->norders++;
    }
    post(r);
}

static void net_load(void)
{
    net_orders();
    net_query();
}

static void net_book(void)
{
    uint8_t body[4], out[16];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, EVENT_ID);
    if (net_call(CTP_OP_BOOK, body, sizeof(body), &st, out, sizeof(out), &n) != 0)
        return;
    if (st == CTP_ST_OK && n >= 8)
        post_log("Booked! Order #%u, %u tickets left", ctp_get_u32(out), ctp_get_u32(out + 4));
    else if (st == CTP_ST_SOLD_OUT)
        post_log("Sold out");
    else if (st == CTP_ST_ALREADY_BOOKED)
        post_log("You already have an active order (one ticket per account)");
    else
        post_log("Book: %s", ctp_status_name(st));
    net_load();
}

static void net_cancel(uint32_t order_id)
{
    uint8_t body[4], out[16];
    size_t n = 0;
    uint16_t st;
    ctp_put_u32(body, order_id);
    if (net_call(CTP_OP_CANCEL, body, sizeof(body), &st, out, sizeof(out), &n) != 0)
        return;
    if (st == CTP_ST_OK)
        post_log("Cancelled order #%u", order_id);
    else if (st == CTP_ST_NOT_OWNER)
        post_log("Cancel failed: order #%u is not yours or already cancelled", order_id);
    else
        post_log("Cancel: %s", ctp_status_name(st));
    net_load();
}

static void net_logout(void)
{
    if (n_fd >= 0 && n_logged_in) {
        uint16_t st;
        ctp_call(n_fd, CTP_OP_LOGOUT, next_rid(), NULL, 0, &st, NULL, 0, NULL);
    }
    net_close();
    net_forget_user();
}

static void net_handle(const job_t *j)
{
    char msg[96];

    switch (j->kind) {
    case J_LOGIN:
        net_close();
        g_strlcpy(n_host, j->host, sizeof(n_host));
        n_port = j->port;
        g_strlcpy(n_user, j->user, sizeof(n_user));
        g_strlcpy(n_pass, j->pass, sizeof(n_pass));
        post_conn(ST_BUSY, "Connecting...");
        switch (net_login()) {
        case 0:
            post_log("Logged in as %s", n_user);
            snprintf(msg, sizeof(msg), "Connected as %s", n_user);
            post_conn(ST_ON, msg);
            net_load();
            return;
        case -1:
            post_log("Cannot connect to %s:%u", n_host, n_port);
            break;
        default:
            break;
        }
        net_forget_user();
        post_conn(ST_OFF, "Disconnected");
        return;
    case J_LOGOUT:
        net_logout();
        post_log("Logged out");
        post_conn(ST_OFF, "Disconnected");
        return;
    case J_QUERY:
        if (n_logged_in)
            net_query();
        return;
    case J_BOOK:
        if (n_logged_in)
            net_book();
        return;
    case J_CANCEL:
        if (n_logged_in)
            net_cancel(j->order_id);
        return;
    case J_HEARTBEAT:
        if (n_logged_in) {
            uint16_t st;
            if (net_call(CTP_OP_HEARTBEAT, NULL, 0, &st, NULL, 0, NULL) == 0)
                post_log("Heartbeat OK");
        }
        return;
    case J_QUIT:
        net_logout();
        return;
    }
}

static gpointer net_main(gpointer unused)
{
    (void)unused;
    for (;;) {
        job_t *j = g_async_queue_pop(g_jobs);
        job_kind_t kind = j->kind;
        net_handle(j);
        memset(j->pass, 0, sizeof(j->pass));
        g_free(j);
        if (kind == J_QUIT)
            return NULL;
        result_t *done = g_new0(result_t, 1);
        done->kind = R_DONE;
        post(done);
    }
}

/* ---- UI thread ---- */

static struct {
    GtkWidget *window, *host, *port, *user, *pass, *login_btn, *logout_btn;
    GtkWidget *status, *stock, *bar, *book_btn, *refresh_btn, *live, *orders, *log;
    int        alive, logged_in, busy, pending;
    gint64     last_tx_ms;
} ui;

static void push_job(job_kind_t kind, uint32_t order_id)
{
    job_t *j = g_new0(job_t, 1);
    j->kind = kind;
    j->order_id = order_id;
    if (kind == J_LOGIN) {
        g_strlcpy(j->host, gtk_entry_get_text(GTK_ENTRY(ui.host)), sizeof(j->host));
        j->port = (uint16_t)atoi(gtk_entry_get_text(GTK_ENTRY(ui.port)));
        g_strlcpy(j->user, gtk_entry_get_text(GTK_ENTRY(ui.user)), sizeof(j->user));
        g_strlcpy(j->pass, gtk_entry_get_text(GTK_ENTRY(ui.pass)), sizeof(j->pass));
    }
    ui.pending++;
    ui.last_tx_ms = g_get_monotonic_time() / 1000;
    g_async_queue_push(g_jobs, j);
}

static void ui_log(const char *text)
{
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ui.log));
    GDateTime *now = g_date_time_new_now_local();
    gchar *stamp = g_date_time_format(now, "%H:%M:%S");
    gchar *line = g_strdup_printf("%s  %s\n", stamp, text);
    GtkTextIter end;

    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_buffer_insert(buf, &end, line, -1);
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(ui.log), &end, 0, FALSE, 0, 0);
    g_free(line);
    g_free(stamp);
    g_date_time_unref(now);
}

static void ui_update_sensitivity(void)
{
    int idle_out = !ui.logged_in && !ui.busy;
    gtk_widget_set_sensitive(ui.host, idle_out);
    gtk_widget_set_sensitive(ui.port, idle_out);
    gtk_widget_set_sensitive(ui.user, idle_out);
    gtk_widget_set_sensitive(ui.pass, idle_out);
    gtk_widget_set_sensitive(ui.login_btn, idle_out);
    gtk_widget_set_sensitive(ui.logout_btn, ui.logged_in);
    gtk_widget_set_sensitive(ui.book_btn, ui.logged_in);
    gtk_widget_set_sensitive(ui.refresh_btn, ui.logged_in);
    gtk_widget_set_sensitive(ui.orders, ui.logged_in);
}

static void ui_set_conn(const result_t *r)
{
    static const char *const colour[] = { "#c62828", "#ef6c00", "#2e7d32" };
    gchar *markup = g_markup_printf_escaped("<span foreground='%s'>\u25cf</span>  %s",
                                            colour[r->level], r->text);
    gtk_label_set_markup(GTK_LABEL(ui.status), markup);
    g_free(markup);
    ui.logged_in = r->level == ST_ON;
    ui.busy = r->level == ST_BUSY;
    ui_update_sensitivity();
}

static void ui_set_stock(uint32_t remaining, uint32_t total)
{
    gchar *markup = remaining
        ? g_strdup_printf("<span size='xx-large' weight='bold'>%u</span>  / %u tickets left",
                          remaining, total)
        : g_strdup_printf("<span size='xx-large' weight='bold'>Sold out</span>  (%u tickets)",
                          total);
    gtk_label_set_markup(GTK_LABEL(ui.stock), markup);
    g_free(markup);

    gchar *sold = g_strdup_printf("%u sold", total - remaining);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(ui.bar),
                                  total ? (double)(total - remaining) / total : 0.0);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(ui.bar), sold);
    g_free(sold);
}

static void on_cancel_clicked(GtkButton *btn, gpointer unused)
{
    (void)unused;
    uint32_t id = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(btn), "order"));
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(ui.window), GTK_DIALOG_MODAL,
                                            GTK_MESSAGE_QUESTION, GTK_BUTTONS_YES_NO,
                                            "Cancel order #%u?", id);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                                             "The ticket goes back on sale.");
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_YES)
        push_job(J_CANCEL, id);
    gtk_widget_destroy(dlg);
}

static void ui_set_orders(const result_t *r)
{
    GList *rows = gtk_container_get_children(GTK_CONTAINER(ui.orders));
    for (GList *l = rows; l; l = l->next)
        gtk_widget_destroy(l->data);
    g_list_free(rows);

    if (r->norders == 0) {
        GtkWidget *none = gtk_label_new("No orders yet");
        gtk_widget_set_halign(none, GTK_ALIGN_START);
        gtk_list_box_insert(GTK_LIST_BOX(ui.orders), none, -1);
    }
    for (unsigned i = 0; i < r->norders; i++) {
        const order_t *o = &r->orders[i];
        int active = o->state == CTP_ORDER_ACTIVE;
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gchar *name = g_strdup_printf("Order #%u", o->id);
        GtkWidget *label = gtk_label_new(name);
        GtkWidget *state = gtk_label_new(active ? "active" : "cancelled");
        g_free(name);

        gtk_widget_set_halign(label, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(row), label, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(row), state, FALSE, FALSE, 0);
        if (active) {
            GtkWidget *cancel = gtk_button_new_with_label("Cancel");
            gtk_style_context_add_class(gtk_widget_get_style_context(cancel), "destructive-action");
            g_object_set_data(G_OBJECT(cancel), "order", GUINT_TO_POINTER(o->id));
            g_signal_connect(cancel, "clicked", G_CALLBACK(on_cancel_clicked), NULL);
            gtk_box_pack_start(GTK_BOX(row), cancel, FALSE, FALSE, 0);
        }
        gtk_list_box_insert(GTK_LIST_BOX(ui.orders), row, -1);
    }
    gtk_widget_show_all(ui.orders);
}

static gboolean ui_apply(gpointer p)
{
    result_t *r = p;
    if (ui.alive) {
        switch (r->kind) {
        case R_LOG:    ui_log(r->text); break;
        case R_CONN:   ui_set_conn(r); break;
        case R_STOCK:  ui_set_stock(r->remaining, r->total); break;
        case R_ORDERS: ui_set_orders(r); break;
        case R_DONE:   if (ui.pending > 0) ui.pending--; break;
        }
    }
    g_free(r);
    return G_SOURCE_REMOVE;
}

/* Live mode polls stock every second; otherwise a heartbeat keeps the link alive. */
static gboolean on_tick(gpointer unused)
{
    (void)unused;
    if (!ui.logged_in || ui.pending > 0)
        return G_SOURCE_CONTINUE;
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ui.live)))
        push_job(J_QUERY, 0);
    else if (g_get_monotonic_time() / 1000 - ui.last_tx_ms >= HEARTBEAT_MS)
        push_job(J_HEARTBEAT, 0);
    return G_SOURCE_CONTINUE;
}

static void on_login(GtkWidget *w, gpointer unused)
{
    (void)w;
    (void)unused;
    if (!ui.logged_in && !ui.busy)
        push_job(J_LOGIN, 0);
}

static void on_logout(GtkButton *b, gpointer unused)
{
    (void)b;
    (void)unused;
    push_job(J_LOGOUT, 0);
}

static void on_book(GtkButton *b, gpointer unused)
{
    (void)b;
    (void)unused;
    push_job(J_BOOK, 0);
}

static void on_refresh(GtkButton *b, gpointer unused)
{
    (void)b;
    (void)unused;
    push_job(J_QUERY, 0);
}

static void on_destroy(GtkWidget *w, gpointer unused)
{
    (void)w;
    (void)unused;
    ui.alive = 0;
    gtk_main_quit();
}

static GtkWidget *section(const char *title)
{
    gchar *markup = g_markup_printf_escaped("<b>%s</b>", title);
    GtkWidget *label = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(label), markup);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_widget_set_margin_top(label, 8);
    g_free(markup);
    return label;
}

static GtkWidget *entry(const char *text, int width)
{
    GtkWidget *e = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(e), text);
    gtk_entry_set_width_chars(GTK_ENTRY(e), width);
    return e;
}

static void build_ui(const char *host, const char *port, const char *user, const char *pass)
{
    ui.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(ui.window), "Ticket Booking");
    gtk_window_set_default_size(GTK_WINDOW(ui.window), 540, 680);
    g_signal_connect(ui.window, "destroy", G_CALLBACK(on_destroy), NULL);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_container_add(GTK_CONTAINER(ui.window), box);

    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title),
                         "<span size='x-large' weight='bold'>Ticket Booking</span>   Event 1");
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);

    /* Account */
    gtk_box_pack_start(GTK_BOX(box), section("Account"), FALSE, FALSE, 0);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    ui.host = entry(host, 14);
    ui.port = entry(port, 6);
    ui.user = entry(user, 14);
    ui.pass = entry(pass, 14);
    gtk_entry_set_visibility(GTK_ENTRY(ui.pass), FALSE);
    gtk_grid_attach(GTK_GRID(grid), gtk_label_new("Server"), 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui.host, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), gtk_label_new("Port"), 2, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui.port, 3, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), gtk_label_new("User"), 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui.user, 1, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), gtk_label_new("Password"), 2, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui.pass, 3, 1, 1, 1);
    gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    ui.login_btn = gtk_button_new_with_label("Log in");
    ui.logout_btn = gtk_button_new_with_label("Log out");
    ui.status = gtk_label_new(NULL);
    gtk_box_pack_start(GTK_BOX(row), ui.login_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.logout_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.status, FALSE, FALSE, 8);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    g_signal_connect(ui.login_btn, "clicked", G_CALLBACK(on_login), NULL);
    g_signal_connect(ui.pass, "activate", G_CALLBACK(on_login), NULL);
    g_signal_connect(ui.logout_btn, "clicked", G_CALLBACK(on_logout), NULL);

    /* Tickets */
    gtk_box_pack_start(GTK_BOX(box), section("Tickets"), FALSE, FALSE, 0);
    ui.stock = gtk_label_new("Log in to see tickets");
    gtk_widget_set_halign(ui.stock, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(box), ui.stock, FALSE, FALSE, 0);
    ui.bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(ui.bar), TRUE);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(ui.bar), "");
    gtk_box_pack_start(GTK_BOX(box), ui.bar, FALSE, FALSE, 0);

    row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    ui.book_btn = gtk_button_new_with_label("Book a ticket");
    gtk_style_context_add_class(gtk_widget_get_style_context(ui.book_btn), "suggested-action");
    ui.refresh_btn = gtk_button_new_with_label("Refresh");
    ui.live = gtk_check_button_new_with_label("Live update");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ui.live), TRUE);
    gtk_box_pack_start(GTK_BOX(row), ui.book_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.refresh_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.live, FALSE, FALSE, 8);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    g_signal_connect(ui.book_btn, "clicked", G_CALLBACK(on_book), NULL);
    g_signal_connect(ui.refresh_btn, "clicked", G_CALLBACK(on_refresh), NULL);

    /* My orders */
    gtk_box_pack_start(GTK_BOX(box), section("My orders"), FALSE, FALSE, 0);
    ui.orders = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(ui.orders), GTK_SELECTION_NONE);
    GtkWidget *frame = gtk_frame_new(NULL);
    gtk_container_add(GTK_CONTAINER(frame), ui.orders);
    gtk_box_pack_start(GTK_BOX(box), frame, FALSE, FALSE, 0);

    /* Activity log */
    gtk_box_pack_start(GTK_BOX(box), section("Activity"), FALSE, FALSE, 0);
    ui.log = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(ui.log), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(ui.log), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(ui.log), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(ui.log), GTK_WRAP_WORD_CHAR);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), ui.log);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);

    ui.alive = 1;
    result_t off = { .kind = R_CONN, .level = ST_OFF, .text = "Disconnected" };
    ui_set_conn(&off);
    gtk_widget_show_all(ui.window);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1", *port = "9000", *user = "user0001", *pass = "pass0001";
    int opt;

    gtk_init(&argc, &argv);
    while ((opt = getopt(argc, argv, "h:p:u:w:")) != -1) {
        switch (opt) {
        case 'h': host = optarg; break;
        case 'p': port = optarg; break;
        case 'u': user = optarg; break;
        case 'w': pass = optarg; break;
        default:
            fprintf(stderr, "Usage: %s [-h host] [-p port] [-u user] [-w password]\n", argv[0]);
            return 2;
        }
    }
    log_init("gui", NULL, LV_WARN);
    signal(SIGPIPE, SIG_IGN);

    g_jobs = g_async_queue_new();
    build_ui(host, port, user, pass);
    GThread *net = g_thread_new("net", net_main, NULL);
    g_timeout_add(TICK_MS, on_tick, NULL);
    gtk_main();

    g_atomic_int_set(&g_quitting, 1);
    push_job(J_QUIT, 0);
    g_thread_join(net);
    return 0;
}
