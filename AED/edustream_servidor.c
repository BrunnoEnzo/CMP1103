#include "edustream_common.h"
#include <time.h>

#define MAX_STUDENTS 64
#define UDP_BUF_SIZE 65536

typedef struct {
    gboolean active;
    char ip[64];
    int udp_port;
    struct sockaddr_in addr;
    guint64 packets_sent;
    guint64 bytes_sent;
    time_t joined_at;
} StudentPeer;

typedef struct {
    gboolean live;
    char title[128];
    char teacher[96];
    char resolution[32];
    int fps;
    int bitrate;
    gboolean has_audio;
    char teacher_ip[64];
} ClassSession;

typedef struct {
    GtkWidget *window;
    GtkWidget *lbl_badge;
    GtkWidget *btn_theme;
    GtkWidget *spin_signal_port;
    GtkWidget *spin_ingest_port;
    GtkWidget *btn_start;
    GtkWidget *btn_stop;
    GtkWidget *lbl_status;

    /* Cards de metricas */
    GtkWidget *lbl_val_class;
    GtkWidget *lbl_val_students;
    GtkWidget *lbl_val_bitrate;
    GtkWidget *lbl_val_packets;

    /* Info da aula e lista de alunos */
    GtkWidget *lbl_class_info;
    GtkListStore *students_store;
    GtkTextBuffer *log_buffer;
    GtkWidget *log_view;

    gboolean dark_mode;
    volatile gboolean running;
    int signal_port;
    int ingest_port;

    edu_socket_t tcp_sock;
    edu_socket_t udp_sock;
    GThread *tcp_thread;
    GThread *udp_thread;
    guint ui_timer_id;

    GMutex lock;
    ClassSession session;
    StudentPeer students[MAX_STUDENTS];
    guint64 ingest_packets;
    guint64 ingest_bytes;
    guint64 relay_packets;
    guint64 last_ingest_bytes;
} EduServerApp;

typedef struct {
    EduServerApp *app;
    char *text;
} LogIdleMsg;

static gboolean append_log_idle(gpointer user_data) {
    LogIdleMsg *m = (LogIdleMsg *)user_data;
    EduServerApp *app = m->app;
    if (app && app->log_buffer) {
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(app->log_buffer, &end);
        gtk_text_buffer_insert(app->log_buffer, &end, m->text, -1);
        gtk_text_buffer_get_end_iter(app->log_buffer, &end);
        GtkTextMark *mark = gtk_text_buffer_get_insert(app->log_buffer);
        gtk_text_buffer_place_cursor(app->log_buffer, &end);
        if (app->log_view) {
            gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(app->log_view), mark);
        }
    }
    g_free(m->text);
    g_free(m);
    return G_SOURCE_REMOVE;
}

static void server_log(EduServerApp *app, const char *fmt, ...) {
    char msg[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    char tbuf[16];
    strftime(tbuf, sizeof(tbuf), "%H:%M:%S", tm_info);

    LogIdleMsg *item = g_new(LogIdleMsg, 1);
    item->app = app;
    item->text = g_strdup_printf("[%s] %s\n", tbuf, msg);
    g_idle_add(append_log_idle, item);
}

static int count_active_students_locked(EduServerApp *app) {
    int count = 0;
    for (int i = 0; i < MAX_STUDENTS; i++) {
        if (app->students[i].active) count++;
    }
    return count;
}

/* Processa uma linha de comando TCP de sinalizacao */
static void handle_signaling_command(EduServerApp *app, const char *peer_ip, const char *cmd, char *reply, size_t reply_sz) {
    g_mutex_lock(&app->lock);

    if (strncmp(cmd, "REGISTER|", 9) == 0) {
        /* REGISTER|titulo|professor|resolucao|fps|bitrate|has_audio */
        gchar **parts = g_strsplit(cmd + 9, "|", 6);
        app->session.live = TRUE;
        snprintf(app->session.title, sizeof(app->session.title), "%s", (parts[0] && parts[0][0]) ? parts[0] : "Aula Ao Vivo");
        snprintf(app->session.teacher, sizeof(app->session.teacher), "%s", (parts[1] && parts[1][0]) ? parts[1] : "Professor");
        snprintf(app->session.resolution, sizeof(app->session.resolution), "%s", (parts[2] && parts[2][0]) ? parts[2] : "640x360");
        app->session.fps = (parts[3] && atoi(parts[3]) > 0) ? atoi(parts[3]) : 25;
        app->session.bitrate = (parts[4] && atoi(parts[4]) > 0) ? atoi(parts[4]) : 800;
        app->session.has_audio = (parts[5] && atoi(parts[5]) == 0) ? FALSE : TRUE;
        snprintf(app->session.teacher_ip, sizeof(app->session.teacher_ip), "%s", peer_ip);
        g_strfreev(parts);

        snprintf(reply, reply_sz, "OK|%d\n", app->ingest_port);
        server_log(app, "PROFESSOR conectado (%s): \"%s\" [%s @ %dfps, %d kbps]",
                   peer_ip, app->session.title, app->session.resolution, app->session.fps, app->session.bitrate);

    } else if (strncmp(cmd, "UNREGISTER", 10) == 0) {
        app->session.live = FALSE;
        snprintf(reply, reply_sz, "OK\n");
        server_log(app, "PROFESSOR (%s) encerrou a aula.", peer_ip);

    } else if (strncmp(cmd, "INFO", 4) == 0) {
        if (app->session.live) {
            snprintf(reply, reply_sz, "LIVE|%s|%s|%s|%d|%d|%d|%d\n",
                     app->session.title, app->session.teacher, app->session.resolution,
                     app->session.fps, app->session.bitrate,
                     app->session.has_audio ? 1 : 0,
                     count_active_students_locked(app));
        } else {
            snprintf(reply, reply_sz, "OFFLINE\n");
        }

    } else if (strncmp(cmd, "JOIN|", 5) == 0) {
        /* JOIN|porta_udp_do_aluno */
        int client_port = atoi(cmd + 5);
        if (client_port <= 0 || client_port > 65535) client_port = EDU_DEFAULT_CLIENT_PORT;

        int slot = -1;
        for (int i = 0; i < MAX_STUDENTS; i++) {
            if (app->students[i].active &&
                strcmp(app->students[i].ip, peer_ip) == 0 &&
                app->students[i].udp_port == client_port) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            for (int i = 0; i < MAX_STUDENTS; i++) {
                if (!app->students[i].active) {
                    slot = i;
                    break;
                }
            }
        }
        if (slot >= 0) {
            StudentPeer *sp = &app->students[slot];
            memset(sp, 0, sizeof(*sp));
            sp->active = TRUE;
            snprintf(sp->ip, sizeof(sp->ip), "%s", peer_ip);
            sp->udp_port = client_port;
            sp->addr.sin_family = AF_INET;
            sp->addr.sin_port = htons((uint16_t)client_port);
            inet_pton(AF_INET, peer_ip, &sp->addr.sin_addr);
            sp->joined_at = time(NULL);

            if (app->session.live) {
                snprintf(reply, reply_sz, "JOINED|%s|%s|%s|%d|%d|%d\n",
                         app->session.title, app->session.teacher, app->session.resolution,
                         app->session.fps, app->session.bitrate, app->session.has_audio ? 1 : 0);
            } else {
                snprintf(reply, reply_sz, "JOINED_WAIT|Aguardando inicio da aula|Professor|640x360|25|800|1\n");
            }
            server_log(app, "ALUNO inscrito: %s:%d (total: %d)", peer_ip, client_port, count_active_students_locked(app));
        } else {
            snprintf(reply, reply_sz, "FULL\n");
        }

    } else if (strncmp(cmd, "LEAVE|", 6) == 0) {
        int client_port = atoi(cmd + 6);
        for (int i = 0; i < MAX_STUDENTS; i++) {
            if (app->students[i].active &&
                strcmp(app->students[i].ip, peer_ip) == 0 &&
                app->students[i].udp_port == client_port) {
                app->students[i].active = FALSE;
                server_log(app, "ALUNO saiu: %s:%d (restantes: %d)", peer_ip, client_port, count_active_students_locked(app));
                break;
            }
        }
        snprintf(reply, reply_sz, "BYE\n");

    } else if (strncmp(cmd, "PING", 4) == 0) {
        snprintf(reply, reply_sz, "PONG\n");
    } else {
        snprintf(reply, reply_sz, "ERR|UNKNOWN_CMD\n");
    }

    g_mutex_unlock(&app->lock);
}

/* Thread TCP: recebe conexoes curtas de sinalizacao (Professor e Alunos) */
static gpointer tcp_signaling_worker(gpointer user_data) {
    EduServerApp *app = (EduServerApp *)user_data;

    while (app->running) {
        struct sockaddr_in client_addr;
        edu_socklen_t addr_len = sizeof(client_addr);
        edu_socket_t cli = accept(app->tcp_sock, (struct sockaddr *)&client_addr, &addr_len);
        if (cli == EDU_INVALID_SOCKET) {
            continue;
        }
        edu_set_socket_timeout(cli, 1000);

        char peer_ip[INET_ADDRSTRLEN] = "127.0.0.1";
        inet_ntop(AF_INET, &client_addr.sin_addr, peer_ip, sizeof(peer_ip));

        char buf[512];
        int n = recv(cli, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            buf[n] = '\0';
            char *nl = strpbrk(buf, "\r\n");
            if (nl) *nl = '\0';

            char reply[512];
            handle_signaling_command(app, peer_ip, buf, reply, sizeof(reply));
            send(cli, reply, (int)strlen(reply), 0);
        }
        edu_close_socket(cli);
    }
    return NULL;
}

/* Thread UDP: recebe fluxo MPEG-TS do Professor e replica (fan-out) para todos os Alunos */
static gpointer udp_relay_worker(gpointer user_data) {
    EduServerApp *app = (EduServerApp *)user_data;
    unsigned char *buf = (unsigned char *)malloc(UDP_BUF_SIZE);
    if (!buf) return NULL;

    while (app->running) {
        struct sockaddr_in src_addr;
        edu_socklen_t src_len = sizeof(src_addr);
        int n = recvfrom(app->udp_sock, (char *)buf, UDP_BUF_SIZE, 0,
                         (struct sockaddr *)&src_addr, &src_len);
        if (n <= 0) {
            continue;
        }

        g_mutex_lock(&app->lock);
        app->ingest_packets++;
        app->ingest_bytes += (guint64)n;

        for (int i = 0; i < MAX_STUDENTS; i++) {
            if (app->students[i].active) {
                sendto(app->udp_sock, (const char *)buf, n, 0,
                       (struct sockaddr *)&app->students[i].addr,
                       sizeof(app->students[i].addr));
                app->students[i].packets_sent++;
                app->students[i].bytes_sent += (guint64)n;
                app->relay_packets++;
            }
        }
        g_mutex_unlock(&app->lock);
    }

    free(buf);
    return NULL;
}

/* Atualiza cards de metricas e tabela de alunos a cada 500ms na thread GTK */
static gboolean update_dashboard_timer(gpointer user_data) {
    EduServerApp *app = (EduServerApp *)user_data;
    if (!app->running) return G_SOURCE_REMOVE;

    g_mutex_lock(&app->lock);
    gboolean live = app->session.live;
    int num_students = count_active_students_locked(app);
    guint64 cur_bytes = app->ingest_bytes;
    guint64 delta_bytes = cur_bytes - app->last_ingest_bytes;
    app->last_ingest_bytes = cur_bytes;
    double kbps = (delta_bytes * 8.0) / 0.5 / 1000.0; /* intervalo de 500ms */
    guint64 total_relay = app->relay_packets;

    gtk_label_set_text(GTK_LABEL(app->lbl_val_class), live ? "AO VIVO" : "Aguardando");
    edu_set_status_class(app->lbl_val_class, live ? "edu-status-ok" : "edu-status-muted");

    gchar *s_num = g_strdup_printf("%d", num_students);
    gtk_label_set_text(GTK_LABEL(app->lbl_val_students), s_num);
    g_free(s_num);

    gchar *s_kbps = g_strdup_printf("%.0f kbps", kbps);
    gtk_label_set_text(GTK_LABEL(app->lbl_val_bitrate), s_kbps);
    g_free(s_kbps);

    gchar *s_pkts = g_strdup_printf("%llu", (unsigned long long)total_relay);
    gtk_label_set_text(GTK_LABEL(app->lbl_val_packets), s_pkts);
    g_free(s_pkts);

    if (live) {
        gchar *info = g_strdup_printf(
            "Aula Ativa: %s  |  %s  |  %s @ %d fps (%d kbps)  |  Origem: %s",
            app->session.title, app->session.teacher, app->session.resolution,
            app->session.fps, app->session.bitrate, app->session.teacher_ip
        );
        gtk_label_set_text(GTK_LABEL(app->lbl_class_info), info);
        edu_set_status_class(app->lbl_class_info, "edu-status-info");
        g_free(info);
    } else {
        gtk_label_set_text(GTK_LABEL(app->lbl_class_info),
                           "Nenhuma aula em transmissao no momento. Aguardando conexao do Professor...");
        edu_set_status_class(app->lbl_class_info, "edu-status-muted");
    }

    gtk_list_store_clear(app->students_store);
    for (int i = 0; i < MAX_STUDENTS; i++) {
        if (app->students[i].active) {
            GtkTreeIter iter;
            gchar *endpoint = g_strdup_printf("%s:%d", app->students[i].ip, app->students[i].udp_port);
            gchar *pkts = g_strdup_printf("%llu", (unsigned long long)app->students[i].packets_sent);
            gchar *mb = g_strdup_printf("%.2f MB", (double)app->students[i].bytes_sent / (1024.0 * 1024.0));
            gtk_list_store_append(app->students_store, &iter);
            gtk_list_store_set(app->students_store, &iter,
                               0, endpoint,
                               1, pkts,
                               2, mb,
                               3, live ? "Recebendo fluxo" : "Aguardando aula",
                               -1);
            g_free(endpoint);
            g_free(pkts);
            g_free(mb);
        }
    }
    g_mutex_unlock(&app->lock);
    return G_SOURCE_CONTINUE;
}

static void stop_service(GtkButton *btn, gpointer user_data) {
    (void)btn;
    EduServerApp *app = (EduServerApp *)user_data;
    if (!app->running) return;

    app->running = FALSE;

    if (app->ui_timer_id > 0) {
        g_source_remove(app->ui_timer_id);
        app->ui_timer_id = 0;
    }

    if (app->tcp_sock != EDU_INVALID_SOCKET) {
        edu_close_socket(app->tcp_sock);
        app->tcp_sock = EDU_INVALID_SOCKET;
    }
    if (app->udp_sock != EDU_INVALID_SOCKET) {
        edu_close_socket(app->udp_sock);
        app->udp_sock = EDU_INVALID_SOCKET;
    }

    if (app->tcp_thread) {
        g_thread_join(app->tcp_thread);
        app->tcp_thread = NULL;
    }
    if (app->udp_thread) {
        g_thread_join(app->udp_thread);
        app->udp_thread = NULL;
    }

    g_mutex_lock(&app->lock);
    app->session.live = FALSE;
    memset(app->students, 0, sizeof(app->students));
    g_mutex_unlock(&app->lock);

    gtk_list_store_clear(app->students_store);
    gtk_widget_set_sensitive(app->btn_start, TRUE);
    gtk_widget_set_sensitive(app->btn_stop, FALSE);
    gtk_widget_set_sensitive(app->spin_signal_port, TRUE);
    gtk_widget_set_sensitive(app->spin_ingest_port, TRUE);

    gtk_label_set_text(GTK_LABEL(app->lbl_badge), "PARADO");
    edu_set_badge_class(app->lbl_badge, "edu-badge-off");
    gtk_label_set_text(GTK_LABEL(app->lbl_status), "Servico interrompido.");
    edu_set_status_class(app->lbl_status, "edu-status-muted");
    server_log(app, "Servico de Sinalizacao e Streaming encerrado.");
}

static void start_service(GtkButton *btn, gpointer user_data) {
    (void)btn;
    EduServerApp *app = (EduServerApp *)user_data;
    if (app->running) return;

    app->signal_port = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_signal_port));
    app->ingest_port = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_ingest_port));

    /* Socket TCP de Sinalizacao */
    app->tcp_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (app->tcp_sock == EDU_INVALID_SOCKET) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Erro ao criar socket TCP.");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        return;
    }
    int opt = 1;
    setsockopt(app->tcp_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
    edu_set_socket_timeout(app->tcp_sock, 400);

    struct sockaddr_in tcp_addr;
    memset(&tcp_addr, 0, sizeof(tcp_addr));
    tcp_addr.sin_family = AF_INET;
    tcp_addr.sin_addr.s_addr = INADDR_ANY;
    tcp_addr.sin_port = htons((uint16_t)app->signal_port);

    if (bind(app->tcp_sock, (struct sockaddr *)&tcp_addr, sizeof(tcp_addr)) != 0 ||
        listen(app->tcp_sock, 16) != 0) {
        edu_close_socket(app->tcp_sock);
        app->tcp_sock = EDU_INVALID_SOCKET;
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Falha ao abrir porta TCP (porta em uso?).");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        return;
    }

    /* Socket UDP de Ingestao e Relay */
    app->udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (app->udp_sock == EDU_INVALID_SOCKET) {
        edu_close_socket(app->tcp_sock);
        app->tcp_sock = EDU_INVALID_SOCKET;
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Erro ao criar socket UDP.");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        return;
    }
    setsockopt(app->udp_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
    int rcvbuf = 2 * 1024 * 1024;
    setsockopt(app->udp_sock, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
    edu_set_socket_timeout(app->udp_sock, 300);

    struct sockaddr_in udp_addr;
    memset(&udp_addr, 0, sizeof(udp_addr));
    udp_addr.sin_family = AF_INET;
    udp_addr.sin_addr.s_addr = INADDR_ANY;
    udp_addr.sin_port = htons((uint16_t)app->ingest_port);

    if (bind(app->udp_sock, (struct sockaddr *)&udp_addr, sizeof(udp_addr)) != 0) {
        edu_close_socket(app->tcp_sock);
        edu_close_socket(app->udp_sock);
        app->tcp_sock = EDU_INVALID_SOCKET;
        app->udp_sock = EDU_INVALID_SOCKET;
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Falha ao abrir porta UDP de ingestao.");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        return;
    }

    g_mutex_lock(&app->lock);
    app->ingest_packets = 0;
    app->ingest_bytes = 0;
    app->last_ingest_bytes = 0;
    app->relay_packets = 0;
    app->session.live = FALSE;
    memset(app->students, 0, sizeof(app->students));
    g_mutex_unlock(&app->lock);

    app->running = TRUE;
    app->tcp_thread = g_thread_new("edu-tcp-signal", tcp_signaling_worker, app);
    app->udp_thread = g_thread_new("edu-udp-relay", udp_relay_worker, app);
    app->ui_timer_id = g_timeout_add(500, update_dashboard_timer, app);

    gtk_widget_set_sensitive(app->btn_start, FALSE);
    gtk_widget_set_sensitive(app->btn_stop, TRUE);
    gtk_widget_set_sensitive(app->spin_signal_port, FALSE);
    gtk_widget_set_sensitive(app->spin_ingest_port, FALSE);

    gtk_label_set_text(GTK_LABEL(app->lbl_badge), "ATIVO");
    edu_set_badge_class(app->lbl_badge, "edu-badge-ok");

    gchar *st = g_strdup_printf("Sinalizacao TCP :%d  |  Ingestao/Relay UDP :%d ativo",
                                app->signal_port, app->ingest_port);
    gtk_label_set_text(GTK_LABEL(app->lbl_status), st);
    edu_set_status_class(app->lbl_status, "edu-status-ok");
    g_free(st);

    server_log(app, "Servico iniciado — Sinalizacao TCP :%d | Ingestao UDP :%d",
               app->signal_port, app->ingest_port);
}

static void toggle_theme(GtkButton *btn, gpointer user_data) {
    EduServerApp *app = (EduServerApp *)user_data;
    app->dark_mode = !app->dark_mode;
    edu_apply_theme(app->dark_mode);
    gtk_button_set_label(btn, app->dark_mode ? "Tema Claro" : "Tema Escuro");
}

static void on_destroy(GtkWidget *w, gpointer user_data) {
    (void)w;
    EduServerApp *app = (EduServerApp *)user_data;
    stop_service(NULL, app);
    gtk_main_quit();
}

static GtkWidget *make_metric_card(const char *label_txt, const char *init_val, GtkWidget **val_out) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    edu_add_class(box, "edu-metric-card");
    GtkWidget *l1 = gtk_label_new(label_txt);
    gtk_label_set_xalign(GTK_LABEL(l1), 0.0f);
    edu_add_class(l1, "edu-metric-label");

    GtkWidget *l2 = gtk_label_new(init_val);
    gtk_label_set_xalign(GTK_LABEL(l2), 0.0f);
    edu_add_class(l2, "edu-metric-value");

    gtk_box_pack_start(GTK_BOX(box), l1, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), l2, FALSE, FALSE, 0);
    *val_out = l2;
    return box;
}

int main(int argc, char *argv[]) {
    edu_net_init();
    gtk_init(&argc, &argv);

    EduServerApp app;
    memset(&app, 0, sizeof(app));
    app.tcp_sock = EDU_INVALID_SOCKET;
    app.udp_sock = EDU_INVALID_SOCKET;
    g_mutex_init(&app.lock);

    /* Tema claro explicito por padrao (imune a dark mode forcado do SO) */
    app.dark_mode = FALSE;
    edu_apply_theme(app.dark_mode);

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "EduStream — Servico de Sinalizacao e Streaming");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 980, 620);
    gtk_window_set_position(GTK_WINDOW(app.window), GTK_WIN_POS_CENTER);
    g_signal_connect(app.window, "destroy", G_CALLBACK(on_destroy), &app);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app.window), root);

    /* ---- HEADER ---- */
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    edu_add_class(header, "edu-header");
    gtk_box_pack_start(GTK_BOX(root), header, FALSE, FALSE, 0);

    GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *lbl_t = gtk_label_new("EduStream — Servico de Streaming");
    gtk_label_set_xalign(GTK_LABEL(lbl_t), 0.0f);
    edu_add_class(lbl_t, "edu-title");
    GtkWidget *lbl_sub = gtk_label_new("Servidor de Sinalizacao TCP e Distribuicao UDP (Relay 1-para-N)");
    gtk_label_set_xalign(GTK_LABEL(lbl_sub), 0.0f);
    edu_add_class(lbl_sub, "edu-subtitle");
    gtk_box_pack_start(GTK_BOX(title_box), lbl_t, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(title_box), lbl_sub, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(header), title_box, TRUE, TRUE, 0);

    gchar *ips = edu_get_local_ips();
    gchar *ip_txt = g_strdup_printf("IP Servidor: %s", ips);
    GtkWidget *lbl_ip = gtk_label_new(ip_txt);
    edu_add_class(lbl_ip, "edu-ip-pill");
    gtk_widget_set_valign(lbl_ip, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(header), lbl_ip, FALSE, FALSE, 0);
    g_free(ips);
    g_free(ip_txt);

    app.lbl_badge = gtk_label_new("PARADO");
    edu_add_class(app.lbl_badge, "edu-badge-off");
    gtk_widget_set_valign(app.lbl_badge, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(header), app.lbl_badge, FALSE, FALSE, 0);

    app.btn_theme = gtk_button_new_with_label("Tema Escuro");
    edu_add_class(app.btn_theme, "edu-btn-header");
    gtk_widget_set_valign(app.btn_theme, GTK_ALIGN_CENTER);
    g_signal_connect(app.btn_theme, "clicked", G_CALLBACK(toggle_theme), &app);
    gtk_box_pack_start(GTK_BOX(header), app.btn_theme, FALSE, FALSE, 0);

    /* ---- CONTEUDO PRINCIPAL ---- */
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(body), 14);
    gtk_box_pack_start(GTK_BOX(root), body, TRUE, TRUE, 0);

    /* Barra de controle */
    GtkWidget *ctrl_card = edu_create_card(NULL, NULL);
    GtkWidget *ctrl_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(ctrl_card), ctrl_row, FALSE, FALSE, 0);

    GtkWidget *l_sig = gtk_label_new("Porta Sinalizacao (TCP):");
    edu_add_class(l_sig, "edu-field-label");
    app.spin_signal_port = gtk_spin_button_new_with_range(1024, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_signal_port), EDU_DEFAULT_SIGNAL_PORT);

    GtkWidget *l_udp = gtk_label_new("Porta Ingestao (UDP):");
    edu_add_class(l_udp, "edu-field-label");
    app.spin_ingest_port = gtk_spin_button_new_with_range(1024, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_ingest_port), EDU_DEFAULT_INGEST_PORT);

    app.btn_start = gtk_button_new_with_label("Iniciar Servico");
    edu_add_class(app.btn_start, "edu-btn-success");
    g_signal_connect(app.btn_start, "clicked", G_CALLBACK(start_service), &app);

    app.btn_stop = gtk_button_new_with_label("Parar Servico");
    edu_add_class(app.btn_stop, "edu-btn-danger");
    gtk_widget_set_sensitive(app.btn_stop, FALSE);
    g_signal_connect(app.btn_stop, "clicked", G_CALLBACK(stop_service), &app);

    gtk_box_pack_start(GTK_BOX(ctrl_row), l_sig, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ctrl_row), app.spin_signal_port, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ctrl_row), l_udp, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(ctrl_row), app.spin_ingest_port, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(ctrl_row), app.btn_stop, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(ctrl_row), app.btn_start, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), ctrl_card, FALSE, FALSE, 0);

    /* 4 Cards de metricas responsivos (homogeneos) */
    GtkWidget *metrics_grid = gtk_grid_new();
    gtk_grid_set_column_homogeneous(GTK_GRID(metrics_grid), TRUE);
    gtk_grid_set_column_spacing(GTK_GRID(metrics_grid), 12);
    gtk_grid_attach(GTK_GRID(metrics_grid), make_metric_card("STATUS DA AULA", "Aguardando", &app.lbl_val_class), 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(metrics_grid), make_metric_card("ALUNOS CONECTADOS", "0", &app.lbl_val_students), 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(metrics_grid), make_metric_card("FLUXO DE ENTRADA", "0 kbps", &app.lbl_val_bitrate), 2, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(metrics_grid), make_metric_card("PACOTES REPLICADOS", "0", &app.lbl_val_packets), 3, 0, 1, 1);
    gtk_box_pack_start(GTK_BOX(body), metrics_grid, FALSE, FALSE, 0);

    /* Banner de aula ativa */
    GtkWidget *banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    edu_add_class(banner, "edu-banner-live");
    app.lbl_class_info = gtk_label_new("Inicie o servico para aceitar conexoes do Professor e dos Alunos.");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_class_info), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(app.lbl_class_info), PANGO_ELLIPSIZE_END);
    edu_add_class(app.lbl_class_info, "edu-status-muted");
    gtk_box_pack_start(GTK_BOX(banner), app.lbl_class_info, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(body), banner, FALSE, FALSE, 0);

    /* Paned responsivo: Lista de Alunos (esquerda) + Log de Eventos (direita) */
    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_position(GTK_PANED(paned), 480);
    gtk_box_pack_start(GTK_BOX(body), paned, TRUE, TRUE, 0);

    /* Esquerda: Alunos Conectados */
    GtkWidget *left_card = edu_create_card("Alunos Inscritos na Transmissao", NULL);
    app.students_store = gtk_list_store_new(4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    GtkWidget *tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app.students_store));
    const char *cols[] = {"Endereco (IP:Porta)", "Pacotes", "Volume", "Estado"};
    for (int i = 0; i < 4; i++) {
        GtkCellRenderer *r = gtk_cell_renderer_text_new();
        GtkTreeViewColumn *c = gtk_tree_view_column_new_with_attributes(cols[i], r, "text", i, NULL);
        gtk_tree_view_column_set_expand(c, i == 0 || i == 3);
        gtk_tree_view_append_column(GTK_TREE_VIEW(tree), c);
    }
    GtkWidget *sw_students = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw_students), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(sw_students), tree);
    gtk_box_pack_start(GTK_BOX(left_card), sw_students, TRUE, TRUE, 0);
    gtk_paned_pack1(GTK_PANED(paned), left_card, TRUE, TRUE);

    /* Direita: Log de Sinalizacao */
    GtkWidget *right_card = edu_create_card("Log de Sinalizacao e Streaming", NULL);
    app.log_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app.log_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(app.log_view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app.log_view), GTK_WRAP_WORD_CHAR);
    app.log_buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app.log_view));

    GtkWidget *sw_log = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw_log), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(sw_log), app.log_view);
    gtk_box_pack_start(GTK_BOX(right_card), sw_log, TRUE, TRUE, 0);
    gtk_paned_pack2(GTK_PANED(paned), right_card, TRUE, TRUE);

    /* Rodape de status */
    app.lbl_status = gtk_label_new("Pronto para iniciar.");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_status), 0.0f);
    edu_add_class(app.lbl_status, "edu-status-muted");
    gtk_box_pack_start(GTK_BOX(body), app.lbl_status, FALSE, FALSE, 0);

    gboolean autostart = FALSE;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--autostart") == 0 || strcmp(argv[i], "-a") == 0) {
            autostart = TRUE;
        } else if (strncmp(argv[i], "--signal-port=", 14) == 0) {
            int p = atoi(argv[i] + 14);
            if (p >= 1024 && p <= 65535) gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_signal_port), p);
        } else if (strncmp(argv[i], "--ingest-port=", 14) == 0) {
            int p = atoi(argv[i] + 14);
            if (p >= 1024 && p <= 65535) gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_ingest_port), p);
        }
    }

    gtk_widget_show_all(app.window);
    if (autostart) {
        start_service(NULL, &app);
    }

    gtk_main();

    g_mutex_clear(&app.lock);
    edu_net_cleanup();
    return 0;
}
