/*
 * gui.c - GTK 3 desktop client for CTP v2 rail booking.
 *
 * Pick a route, see every train on it with departure, arrival and free seats,
 * book the selected train, and manage your orders.
 *
 * All socket I/O runs on one network thread so the window never freezes. The
 * UI thread hands it jobs through a queue and receives results through
 * g_idle_add(). Reliability follows the CLI: heartbeat while idle, reconnect
 * with 1/2/4 s backoff, log in again and reload orders, never resend a BOOK.
 * The travel date always comes from TRAINS date=0, as the protocol advises.
 *
 *   ./build/gui [-h host] [-p port] [-u user] [-w password]
 */
#include "logger.h"
#include "netutil.h"
#include "protocol.h"
#include "rail.h"
#include "security.h"

#include <gtk/gtk.h>
#include <getopt.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TICK_MS      1000
#define HEARTBEAT_MS 5000
#define IO_MS        5000
#define MAX_RETRY    5
#define MAX_ORDERS   64
#define MAX_TRAINS   64

typedef enum {
    J_LOGIN, J_LOGOUT, J_TRAINS, J_BOOK, J_CANCEL, J_HEARTBEAT, J_QUIT
} job_kind_t;

typedef struct {
    job_kind_t kind;
    uint32_t   order_id;                 /* J_CANCEL */
    uint32_t   train, date;              /* J_BOOK */
    uint8_t    from, to;                 /* J_LOGIN, J_TRAINS, J_BOOK */
    uint8_t    qty, pref;                /* J_BOOK: seats (1-9), CTP_SEAT_PREF_* */
    char       host[64];
    uint16_t   port;
    char       user[CTP_MAX_USERNAME + 1];
    char       pass[CTP_MAX_PASSWORD + 1];
} job_t;

typedef enum { R_LOG, R_CONN, R_TRAINS, R_TICKET, R_ORDERS, R_DONE } res_kind_t;
typedef enum { ST_OFF, ST_BUSY, ST_ON } conn_level_t;

typedef struct {
    res_kind_t        kind;
    char              text[200];
    conn_level_t      level;             /* R_CONN */
    uint32_t          date;              /* R_TRAINS */
    uint8_t           from, to;          /* R_TRAINS */
    uint32_t          order_id;          /* R_TICKET */
    unsigned          ntrains;
    ctp_train_entry_t trains[MAX_TRAINS];
    unsigned          norders;           /* R_ORDERS */
    ctp_order_entry_t orders[MAX_ORDERS];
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
static uint8_t  n_from = CTP_STN_TAIPEI, n_to = CTP_STN_KAOHSIUNG;   /* route shown */
static ctp_train_entry_t n_trains[MAX_TRAINS];  /* last TRAINS reply for that route */
static size_t   n_ntrains;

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

static void post_ticket(uint32_t order_id, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void post_ticket(uint32_t order_id, const char *fmt, ...)
{
    result_t *r = g_new0(result_t, 1);
    va_list ap;
    r->kind = R_TICKET;
    r->order_id = order_id;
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

static const char *route_status(uint16_t st)
{
    if (st == CTP_ST_INVALID_ROUTE)
        return "INVALID_ROUTE (odd trains run southbound, even trains northbound)";
    return ctp_status_name(st);
}

/*
 * TRAINS date=0 for the current route; posts the list and the date it is for.
 * With the same station on both ends it asks for 1 -> 7 just to learn the date
 * and posts an empty list.
 */
static void net_trains(void)
{
    static uint8_t out[CTP_MAX_BODY];
    static ctp_train_entry_t all[CTP_TRAINS_MAX];
    int same = n_from == n_to;
    ctp_trains_req_t req = { .date = CTP_DATE_DEFAULT,
                             .from = same ? CTP_STN_TAIPEI : n_from,
                             .to = same ? CTP_STN_KAOHSIUNG : n_to };
    uint8_t body[CTP_TRAINS_REQ_SIZE];
    ctp_trains_dates_t d;
    size_t n = 0, cnt = 0;
    uint16_t st;

    ctp_encode_trains_req(body, sizeof(body), &req);
    if (net_call(CTP_OP_TRAINS, body, sizeof(body), &st, out, sizeof(out), &n) != 0)
        return;
    if (st != CTP_ST_OK) {
        post_log("Train list: %s", route_status(st));
        return;
    }
    if (ctp_decode_trains_res(out, n, &d, all, CTP_TRAINS_MAX, &cnt) != 0) {
        post_log("Train list: malformed reply");
        return;
    }
    n_ntrains = same ? 0 : cnt < MAX_TRAINS ? cnt : MAX_TRAINS;
    memcpy(n_trains, all, n_ntrains * sizeof(all[0]));

    result_t *r = g_new0(result_t, 1);
    r->kind = R_TRAINS;
    r->date = d.date;
    r->from = n_from;
    r->to = n_to;
    r->ntrains = (unsigned)n_ntrains;
    memcpy(r->trains, n_trains, n_ntrains * sizeof(n_trains[0]));
    post(r);
}

static void net_orders(void)
{
    static uint8_t out[CTP_MAX_BODY];
    static ctp_order_entry_t all[CTP_ORDERS_MAX];
    uint8_t body[4];
    size_t n = 0, cnt = 0;
    uint16_t st;

    ctp_put_u32(body, CTP_DATE_ALL);
    if (net_call(CTP_OP_ORDER, body, sizeof(body), &st, out, sizeof(out), &n) != 0)
        return;
    if (st != CTP_ST_OK) {
        post_log("Order list: %s", ctp_status_name(st));
        return;
    }
    if (ctp_decode_order_res(out, n, all, CTP_ORDERS_MAX, &cnt) != 0) {
        post_log("Order list: malformed reply");
        return;
    }
    /* the server lists oldest first; keep the newest when there are too many */
    size_t skip = cnt > MAX_ORDERS ? cnt - MAX_ORDERS : 0;
    result_t *r = g_new0(result_t, 1);
    r->kind = R_ORDERS;
    r->norders = (unsigned)(cnt - skip);
    memcpy(r->orders, all + skip, r->norders * sizeof(all[0]));
    post(r);
}

static void net_load(void)
{
    net_orders();
    if (n_fd >= 0)
        net_trains();
}

static const ctp_train_entry_t *cached_train(uint32_t id)
{
    for (size_t i = 0; i < n_ntrains; i++)
        if (n_trains[i].train_id == id)
            return &n_trains[i];
    return NULL;
}

static void net_book(const job_t *j)
{
    ctp_book_req_t req = { .date = j->date, .train_id = j->train, .from = j->from, .to = j->to,
                           .cls = CTP_CLASS_ANY, .seat_pref = j->pref, .qty = j->qty };
    uint8_t body[CTP_BOOK_REQ_SIZE], out[CTP_BOOK_RES_HEAD + 9 * CTP_BOOKED_SEAT_SIZE];
    const char *f = ctp_station_name(j->from), *t = ctp_station_name(j->to);
    size_t n = 0;
    uint16_t st;
    char d[16];

    ctp_encode_book_req(body, sizeof(body), &req);
    if (net_call(CTP_OP_BOOK, body, sizeof(body), &st, out, sizeof(out), &n) != 0)
        return;
    rail_date(j->date, d);
    if (st == CTP_ST_OK) {
        ctp_booked_seat_t seat[9];
        uint32_t left;
        size_t cnt = 0;
        if (ctp_decode_book_res(out, n, &left, seat, 9, &cnt) == 0 && cnt == j->qty) {
            const ctp_train_entry_t *e = j->from == n_from && j->to == n_to ? cached_train(j->train) : NULL;
            char dep[16] = "", arr[16] = "", seats[64] = "", s[8];
            if (e) {
                rail_time(e->depart, dep);
                rail_time(e->arrive, arr);
            }
            for (size_t i = 0; i < cnt; i++) {
                if (i)
                    g_strlcat(seats, ", ", sizeof(seats));
                g_strlcat(seats, rail_seat(&seat[i].seat, s), sizeof(seats));
            }
            if (cnt == 1) {
                post_log("Booked! Order #%u: train %u, %s -> %s, car %u seat %s", seat[0].order_id,
                         j->train, f, t, seat[0].seat.car, seats);
                post_ticket(seat[0].order_id, "Train %u  ·  %s\n%s %s  →  %s %s\nCar %u  ·  Seat %s  ·  Order #%u",
                            j->train, d, f, dep, t, arr, seat[0].seat.car, seats, seat[0].order_id);
            } else {
                post_log("Booked %zu seats! Orders #%u-#%u: train %u, %s -> %s, car %u seats %s", cnt,
                         seat[0].order_id, seat[cnt - 1].order_id, j->train, f, t, seat[0].seat.car,
                         seats);
                post_ticket(seat[0].order_id, "Train %u  ·  %s\n%s %s  →  %s %s\nCar %u  ·  Seats %s  ·  Orders #%u-#%u",
                            j->train, d, f, dep, t, arr, seat[0].seat.car, seats, seat[0].order_id,
                            seat[cnt - 1].order_id);
            }
        } else {
            post_log("Booked, but the reply was malformed; see My orders");
        }
    } else if (st == CTP_ST_SOLD_OUT) {
        if (j->qty == 1)
            post_log("Sold out: no seat is free all the way from %s to %s on train %u", f, t, j->train);
        else
            post_log("Sold out: fewer than %u seats are free from %s to %s on train %u; nothing was booked",
                     j->qty, f, t, j->train);
    } else if (st == CTP_ST_ALREADY_BOOKED) {
        post_log("You already have an active order on train %u for %s (cancel it to book again)",
                 j->train, d);
    } else if (st == CTP_ST_NOT_FOUND) {
        /* The server may sell another date now: the reload below shows it.
         * Never rebook by ourselves; the user should see the new date first. */
        post_log("Not found on %s: nothing was booked; check the date and book again", d);
    } else {
        post_log("Book: %s", route_status(st));
    }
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
        n_from = j->from;
        n_to = j->to;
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
    case J_TRAINS:
        n_from = j->from;
        n_to = j->to;
        if (n_logged_in)
            net_trains();
        return;
    case J_BOOK:
        if (n_logged_in)
            net_book(j);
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

enum { COL_TRAIN, COL_DEPART, COL_ARRIVE, COL_SEATS, COL_LEFT, N_COLS };

static struct {
    GtkWidget    *window, *host, *port, *user, *pass, *login_btn, *logout_btn, *status;
    GtkWidget    *from, *to, *swap_btn, *date_lbl, *trains, *book_btn, *refresh_btn, *live;
    GtkWidget    *qty, *pref;            /* seats per BOOK, seat preference */
    GtkWidget    *ticket, *orders, *log;
    GtkListStore *store;
    int           alive, logged_in, busy, pending, filling;
    uint32_t      date, sel_train;       /* sel_train survives list refreshes */
    uint32_t      ticket_order;          /* order shown under "Your ticket" */
    uint8_t       list_from, list_to;    /* route of the list on screen */
    gint64        last_tx_ms;
} ui;

static uint8_t combo_station(GtkWidget *combo)
{
    return (uint8_t)(gtk_combo_box_get_active(GTK_COMBO_BOX(combo)) + 1);
}

static job_t *new_job(job_kind_t kind)
{
    job_t *j = g_new0(job_t, 1);
    j->kind = kind;
    if (ui.alive) {   /* the combos are gone once the window is destroyed */
        j->from = combo_station(ui.from);
        j->to = combo_station(ui.to);
    }
    return j;
}

static void send_job(job_t *j)
{
    ui.pending++;
    ui.last_tx_ms = g_get_monotonic_time() / 1000;
    g_async_queue_push(g_jobs, j);
}

static void push_job(job_kind_t kind, uint32_t order_id)
{
    job_t *j = new_job(kind);
    j->order_id = order_id;
    if (kind == J_LOGIN) {
        g_strlcpy(j->host, gtk_entry_get_text(GTK_ENTRY(ui.host)), sizeof(j->host));
        j->port = (uint16_t)atoi(gtk_entry_get_text(GTK_ENTRY(ui.port)));
        g_strlcpy(j->user, gtk_entry_get_text(GTK_ENTRY(ui.user)), sizeof(j->user));
        g_strlcpy(j->pass, gtk_entry_get_text(GTK_ENTRY(ui.pass)), sizeof(j->pass));
    }
    send_job(j);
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
    gtk_widget_set_sensitive(ui.book_btn, ui.logged_in && ui.sel_train && ui.date);
    gtk_widget_set_sensitive(ui.refresh_btn, ui.logged_in);
    gtk_widget_set_sensitive(ui.orders, ui.logged_in);
}

static void ui_set_conn(const result_t *r)
{
    static const char *const colour[] = { "#c62828", "#ef6c00", "#2e7d32" };
    gchar *markup = g_markup_printf_escaped("<span foreground='%s'>●</span>  %s",
                                            colour[r->level], r->text);
    gtk_label_set_markup(GTK_LABEL(ui.status), markup);
    g_free(markup);
    ui.logged_in = r->level == ST_ON;
    ui.busy = r->level == ST_BUSY;
    ui_update_sensitivity();
}

static void ui_set_trains(const result_t *r)
{
    char d[16], dep[16], arr[16], seats[24];
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(ui.trains));
    GtkTreeIter it, keep;
    int found = 0;

    if (r->date != ui.date && ui.date)
        ui_log("The server now sells another travel date; the list shows it");
    ui.date = r->date;
    ui.list_from = r->from;
    ui.list_to = r->to;
    gchar *markup = r->from == r->to
        ? g_markup_printf_escaped("Travel date <b>%s</b>   ·   pick two different stations",
                                  rail_date(r->date, d))
        : g_markup_printf_escaped("Travel date <b>%s</b>   ·   %s → %s",
                                  rail_date(r->date, d), ctp_station_name(r->from),
                                  ctp_station_name(r->to));
    gtk_label_set_markup(GTK_LABEL(ui.date_lbl), markup);
    g_free(markup);

    /* Same trains as on screen (the live update case): rewrite the rows in
     * place so the scroll position and selection stay where the user left them. */
    GtkTreeModel *m = GTK_TREE_MODEL(ui.store);
    int same = gtk_tree_model_iter_n_children(m, NULL) == (gint)r->ntrains;
    for (unsigned i = 0; same && i < r->ntrains; i++) {
        guint id = 0;
        gtk_tree_model_iter_nth_child(m, &it, NULL, (gint)i);
        gtk_tree_model_get(m, &it, COL_TRAIN, &id, -1);
        same = id == r->trains[i].train_id;
    }

    ui.filling = 1;   /* clearing the store fires "changed"; keep sel_train */
    if (!same)
        gtk_list_store_clear(ui.store);
    for (unsigned i = 0; i < r->ntrains; i++) {
        const ctp_train_entry_t *e = &r->trains[i];
        if (e->left_standard)
            snprintf(seats, sizeof(seats), "%u", e->left_standard);
        else
            snprintf(seats, sizeof(seats), "Sold out");
        if (same)
            gtk_tree_model_iter_nth_child(m, &it, NULL, (gint)i);
        else
            gtk_list_store_append(ui.store, &it);
        gtk_list_store_set(ui.store, &it, COL_TRAIN, e->train_id,
                           COL_DEPART, rail_time(e->depart, dep), COL_ARRIVE, rail_time(e->arrive, arr),
                           COL_SEATS, seats, COL_LEFT, e->left_standard, -1);
        if (e->train_id == ui.sel_train) {
            keep = it;
            found = 1;
        }
    }
    if (found && !same)
        gtk_tree_selection_select_iter(sel, &keep);
    else if (!found)
        ui.sel_train = 0;
    ui.filling = 0;
    ui_update_sensitivity();
}

static void ui_set_ticket(uint32_t order_id, const char *text)
{
    ui.ticket_order = order_id;
    gchar *markup = g_markup_printf_escaped("<span size='large'>%s</span>", text);
    gtk_label_set_markup(GTK_LABEL(ui.ticket), markup);
    g_free(markup);
}

static void on_cancel_clicked(GtkButton *btn, gpointer unused)
{
    (void)unused;
    uint32_t id = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(btn), "order"));
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(ui.window), GTK_DIALOG_MODAL,
                                            GTK_MESSAGE_QUESTION, GTK_BUTTONS_YES_NO,
                                            "Cancel order #%u?", id);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg),
                                             "The seat goes back on sale.");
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
    for (unsigned i = r->norders; i-- > 0;) {   /* newest first */
        const ctp_order_entry_t *o = &r->orders[i];
        int active = o->state == CTP_ORDER_ACTIVE;
        if (!active && o->order_id == ui.ticket_order) {
            gchar *msg = g_strdup_printf("Order #%u was cancelled", o->order_id);
            ui_set_ticket(0, msg);
            g_free(msg);
        }
        char d[16], s[8];
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gchar *text = g_strdup_printf("#%u   %s   Train %u   %s → %s   Car %u Seat %s",
                                      o->order_id, rail_date(o->date, d), o->train_id,
                                      ctp_station_name(o->from), ctp_station_name(o->to),
                                      o->seat.car, rail_seat(&o->seat, s));
        GtkWidget *label = gtk_label_new(text);
        GtkWidget *state = gtk_label_new(active ? "active" : "cancelled");
        g_free(text);

        gtk_widget_set_halign(label, GTK_ALIGN_START);
        gtk_widget_set_sensitive(label, active);
        gtk_box_pack_start(GTK_BOX(row), label, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(row), state, FALSE, FALSE, 0);
        if (active) {
            GtkWidget *cancel = gtk_button_new_with_label("Cancel");
            gtk_style_context_add_class(gtk_widget_get_style_context(cancel), "destructive-action");
            g_object_set_data(G_OBJECT(cancel), "order", GUINT_TO_POINTER(o->order_id));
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
        case R_TRAINS: ui_set_trains(r); break;
        case R_TICKET: ui_set_ticket(r->order_id, r->text); break;
        case R_ORDERS: ui_set_orders(r); break;
        case R_DONE:   if (ui.pending > 0) ui.pending--; break;
        }
    }
    g_free(r);
    return G_SOURCE_REMOVE;
}

/* Live mode reloads the train list every second; otherwise a heartbeat keeps the link alive. */
static gboolean on_tick(gpointer unused)
{
    (void)unused;
    if (!ui.logged_in || ui.pending > 0)
        return G_SOURCE_CONTINUE;
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ui.live)) &&
        combo_station(ui.from) != combo_station(ui.to))
        push_job(J_TRAINS, 0);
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

static void on_route_changed(GtkComboBox *c, gpointer unused)
{
    (void)c;
    (void)unused;
    if (combo_station(ui.from) == combo_station(ui.to)) {
        ui_log("Pick two different stations");
        return;
    }
    if (ui.logged_in)
        push_job(J_TRAINS, 0);
}

static void on_swap(GtkButton *b, gpointer unused)
{
    (void)b;
    (void)unused;
    int f = gtk_combo_box_get_active(GTK_COMBO_BOX(ui.from));
    int t = gtk_combo_box_get_active(GTK_COMBO_BOX(ui.to));
    g_signal_handlers_block_by_func(ui.from, on_route_changed, NULL);
    gtk_combo_box_set_active(GTK_COMBO_BOX(ui.from), t);
    g_signal_handlers_unblock_by_func(ui.from, on_route_changed, NULL);
    gtk_combo_box_set_active(GTK_COMBO_BOX(ui.to), f);   /* fires one reload */
}

static void on_train_selected(GtkTreeSelection *sel, gpointer unused)
{
    (void)unused;
    GtkTreeModel *m;
    GtkTreeIter it;
    if (ui.filling)
        return;
    ui.sel_train = 0;
    if (gtk_tree_selection_get_selected(sel, &m, &it))
        gtk_tree_model_get(m, &it, COL_TRAIN, &ui.sel_train, -1);
    ui_update_sensitivity();
}

static void on_book(GtkWidget *w, gpointer unused)
{
    (void)w;
    (void)unused;
    if (!ui.logged_in || !ui.sel_train || !ui.date)
        return;
    job_t *j = new_job(J_BOOK);
    j->train = ui.sel_train;
    j->date = ui.date;
    j->from = ui.list_from;   /* the route the user is looking at */
    j->to = ui.list_to;
    j->qty = (uint8_t)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(ui.qty));
    j->pref = (uint8_t)gtk_combo_box_get_active(GTK_COMBO_BOX(ui.pref));   /* index = CTP_SEAT_PREF_* */
    send_job(j);
}

static void on_row_activated(GtkTreeView *v, GtkTreePath *p, GtkTreeViewColumn *c, gpointer d)
{
    (void)v;
    (void)p;
    (void)c;
    on_book(NULL, d);
}

static void on_refresh(GtkButton *b, gpointer unused)
{
    (void)b;
    (void)unused;
    push_job(J_TRAINS, 0);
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

static GtkWidget *station_combo(uint8_t active)
{
    GtkWidget *c = gtk_combo_box_text_new();
    for (uint8_t id = 1; id <= CTP_STATION_COUNT; id++)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(c), ctp_station_name(id));
    gtk_combo_box_set_active(GTK_COMBO_BOX(c), active - 1);
    return c;
}

static void add_column(const char *title, int col, float xalign)
{
    GtkCellRenderer *r = gtk_cell_renderer_text_new();
    g_object_set(r, "xalign", xalign, NULL);
    GtkTreeViewColumn *c = gtk_tree_view_column_new_with_attributes(title, r, "text", col, NULL);
    gtk_tree_view_column_set_expand(c, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(ui.trains), c);
}

static void build_ui(const char *host, const char *port, const char *user, const char *pass)
{
    ui.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(ui.window), "Rail Ticket Booking");
    gtk_window_set_default_size(GTK_WINDOW(ui.window), 640, 820);
    g_signal_connect(ui.window, "destroy", G_CALLBACK(on_destroy), NULL);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_container_add(GTK_CONTAINER(ui.window), box);

    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title),
                         "<span size='x-large' weight='bold'>Rail Ticket Booking</span>");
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

    /* Route */
    gtk_box_pack_start(GTK_BOX(box), section("Route"), FALSE, FALSE, 0);
    row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    ui.from = station_combo(CTP_STN_TAIPEI);
    ui.to = station_combo(CTP_STN_KAOHSIUNG);
    ui.swap_btn = gtk_button_new_with_label("⇄");
    gtk_widget_set_tooltip_text(ui.swap_btn, "Swap direction");
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("From"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.from, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.swap_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("To"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.to, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    g_signal_connect(ui.from, "changed", G_CALLBACK(on_route_changed), NULL);
    g_signal_connect(ui.to, "changed", G_CALLBACK(on_route_changed), NULL);
    g_signal_connect(ui.swap_btn, "clicked", G_CALLBACK(on_swap), NULL);

    /* Trains */
    gtk_box_pack_start(GTK_BOX(box), section("Trains"), FALSE, FALSE, 0);
    ui.date_lbl = gtk_label_new("Log in to see trains");
    gtk_widget_set_halign(ui.date_lbl, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(box), ui.date_lbl, FALSE, FALSE, 0);
    ui.store = gtk_list_store_new(N_COLS, G_TYPE_UINT, G_TYPE_STRING, G_TYPE_STRING,
                                  G_TYPE_STRING, G_TYPE_UINT);
    ui.trains = gtk_tree_view_new_with_model(GTK_TREE_MODEL(ui.store));
    g_object_unref(ui.store);
    add_column("Train", COL_TRAIN, 0.0f);
    add_column("Departs", COL_DEPART, 0.0f);
    add_column("Arrives", COL_ARRIVE, 0.0f);
    add_column("Seats left", COL_SEATS, 1.0f);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(ui.trains));
    g_signal_connect(sel, "changed", G_CALLBACK(on_train_selected), NULL);
    g_signal_connect(ui.trains, "row-activated", G_CALLBACK(on_row_activated), NULL);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 200);
    gtk_container_add(GTK_CONTAINER(scroll), ui.trains);
    GtkWidget *frame = gtk_frame_new(NULL);
    gtk_container_add(GTK_CONTAINER(frame), scroll);
    gtk_box_pack_start(GTK_BOX(box), frame, TRUE, TRUE, 0);

    row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    ui.book_btn = gtk_button_new_with_label("Book selected train");
    gtk_style_context_add_class(gtk_widget_get_style_context(ui.book_btn), "suggested-action");
    ui.refresh_btn = gtk_button_new_with_label("Refresh");
    ui.live = gtk_check_button_new_with_label("Live update");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ui.live), TRUE);
    ui.qty = gtk_spin_button_new_with_range(1, 9, 1);
    gtk_widget_set_tooltip_text(ui.qty, "Seats to book at once: all of them or none");
    ui.pref = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ui.pref), "Any seat");   /* CTP_SEAT_PREF_NONE */
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ui.pref), "Window");     /* CTP_SEAT_PREF_WINDOW */
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(ui.pref), "Aisle");      /* CTP_SEAT_PREF_AISLE */
    gtk_combo_box_set_active(GTK_COMBO_BOX(ui.pref), 0);
    gtk_widget_set_tooltip_text(ui.pref, "Window seats are A and D, aisle seats B and C");
    gtk_box_pack_start(GTK_BOX(row), ui.book_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new("Seats"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.qty, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.pref, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.refresh_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), ui.live, FALSE, FALSE, 8);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    g_signal_connect(ui.book_btn, "clicked", G_CALLBACK(on_book), NULL);
    g_signal_connect(ui.refresh_btn, "clicked", G_CALLBACK(on_refresh), NULL);

    /* Last ticket */
    gtk_box_pack_start(GTK_BOX(box), section("Your ticket"), FALSE, FALSE, 0);
    ui.ticket = gtk_label_new("Select a train and press Book (or double-click it)");
    gtk_widget_set_halign(ui.ticket, GTK_ALIGN_START);
    gtk_label_set_yalign(GTK_LABEL(ui.ticket), 0.0f);
    PangoLayout *pl = gtk_widget_create_pango_layout(ui.ticket, NULL);
    pango_layout_set_markup(pl, "<span size='large'>X\nX\nX</span>", -1);
    int ticket_h;
    pango_layout_get_pixel_size(pl, NULL, &ticket_h);
    g_object_unref(pl);
    gtk_widget_set_size_request(ui.ticket, -1, ticket_h);   /* a booked ticket is 3 lines */
    gtk_box_pack_start(GTK_BOX(box), ui.ticket, FALSE, FALSE, 0);

    /* My orders */
    gtk_box_pack_start(GTK_BOX(box), section("My orders"), FALSE, FALSE, 0);
    ui.orders = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(ui.orders), GTK_SELECTION_NONE);
    scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 126);
    gtk_container_add(GTK_CONTAINER(scroll), ui.orders);
    frame = gtk_frame_new(NULL);
    gtk_container_add(GTK_CONTAINER(frame), scroll);
    gtk_box_pack_start(GTK_BOX(box), frame, FALSE, FALSE, 0);

    /* Activity log */
    gtk_box_pack_start(GTK_BOX(box), section("Activity"), FALSE, FALSE, 0);
    ui.log = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(ui.log), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(ui.log), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(ui.log), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(ui.log), GTK_WRAP_WORD_CHAR);
    scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 72);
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
