#include "edustream_common.h"

typedef struct {
    GtkWidget *window;
    GtkWidget *lbl_badge;
    GtkWidget *btn_theme;
    GtkWidget *btn_fullscreen;

    /* Barra de conexao */
    GtkWidget *combo_mode;
    GtkWidget *entry_host;
    GtkWidget *spin_signal_port;
    GtkWidget *spin_udp_port;
    GtkWidget *btn_discover;
    GtkWidget *btn_join;
    GtkWidget *btn_leave;

    /* Banner da aula */
    GtkWidget *lbl_class_banner;

    /* Area de reproducao responsiva */
    GtkWidget *video_stage;
    GtkWidget *placeholder_box;
    GtkWidget *video_widget;

    /* Controles inferiores & telemetria */
    GtkWidget *scale_volume;
    GtkWidget *btn_mute;
    GtkWidget *combo_buffer;
    GtkWidget *lbl_fps;
    GtkWidget *lbl_bitrate;
    GtkWidget *lbl_packets;
    GtkWidget *lbl_av_state;
    GtkWidget *lbl_status;

    /* GStreamer */
    GstElement *pipeline;
    GstElement *q_vid;
    GstElement *q_aud;
    GstElement *aconv;
    GstElement *vol_elem;
    guint bus_watch_id;
    guint ui_timer_id;

    gboolean dark_mode;
    gboolean fullscreen;
    gboolean watching;
    gboolean muted;
    gboolean joined_server;
    char active_host[128];
    int active_signal_port;
    int active_udp_port;

    GMutex stats_lock;
    guint64 rx_packets;
    guint64 rx_bytes;
    guint64 last_rx_bytes;
    double current_fps;
    double avg_fps;
    double drop_rate;
    gboolean video_linked;
    gboolean audio_linked;
} EduAlunoApp;

static void leave_class(GtkButton *btn, gpointer user_data);

/* Pad probe na saida do udpsrc para contabilizar pacotes e bytes recebidos */
static GstPadProbeReturn udpsrc_probe_cb(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void)pad;
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    if (info->type & GST_PAD_PROBE_TYPE_BUFFER) {
        GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
        if (buf) {
            gsize sz = gst_buffer_get_size(buf);
            g_mutex_lock(&app->stats_lock);
            app->rx_packets++;
            app->rx_bytes += (guint64)sz;
            g_mutex_unlock(&app->stats_lock);
        }
    }
    return GST_PAD_PROBE_OK;
}

static void fps_measurements_cb(GstElement *obj, gdouble fps, gdouble droprate, gdouble avgfps, gpointer user_data) {
    (void)obj;
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    g_mutex_lock(&app->stats_lock);
    app->current_fps = fps;
    app->drop_rate = droprate;
    app->avg_fps = avgfps;
    g_mutex_unlock(&app->stats_lock);
}

/* Callback dinamico do decodebin para ligar o audio decodificado ao aconv */
static void audio_decode_pad_added_cb(GstElement *src, GstPad *new_pad, gpointer user_data) {
    (void)src;
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    if (!app->aconv) return;

    GstPad *sink_pad = gst_element_get_static_pad(app->aconv, "sink");
    if (!sink_pad) return;
    if (gst_pad_is_linked(sink_pad)) {
        gst_object_unref(sink_pad);
        return;
    }

    GstCaps *caps = gst_pad_get_current_caps(new_pad);
    if (!caps) caps = gst_pad_query_caps(new_pad, NULL);
    if (caps) {
        GstStructure *st = gst_caps_get_structure(caps, 0);
        const gchar *name = gst_structure_get_name(st);
        if (g_str_has_prefix(name, "audio/x-raw")) {
            if (gst_pad_link(new_pad, sink_pad) == GST_PAD_LINK_OK) {
                g_mutex_lock(&app->stats_lock);
                app->audio_linked = TRUE;
                g_mutex_unlock(&app->stats_lock);
            }
        }
        gst_caps_unref(caps);
    }
    gst_object_unref(sink_pad);
}

/* Callback dinamico do tsdemux: separa fluxo de Video H.264 e fluxo de Audio */
static void tsdemux_pad_added_cb(GstElement *demux, GstPad *new_pad, gpointer user_data) {
    (void)demux;
    EduAlunoApp *app = (EduAlunoApp *)user_data;

    GstCaps *caps = gst_pad_get_current_caps(new_pad);
    if (!caps) caps = gst_pad_query_caps(new_pad, NULL);
    if (!caps) return;

    GstStructure *st = gst_caps_get_structure(caps, 0);
    const gchar *name = gst_structure_get_name(st);

    if (g_str_has_prefix(name, "video/") && app->q_vid) {
        GstPad *sink_pad = gst_element_get_static_pad(app->q_vid, "sink");
        if (sink_pad && !gst_pad_is_linked(sink_pad)) {
            if (gst_pad_link(new_pad, sink_pad) == GST_PAD_LINK_OK) {
                g_mutex_lock(&app->stats_lock);
                app->video_linked = TRUE;
                g_mutex_unlock(&app->stats_lock);
            }
        }
        if (sink_pad) gst_object_unref(sink_pad);
    } else if (g_str_has_prefix(name, "audio/") && app->q_aud) {
        GstPad *sink_pad = gst_element_get_static_pad(app->q_aud, "sink");
        if (sink_pad && !gst_pad_is_linked(sink_pad)) {
            gst_pad_link(new_pad, sink_pad);
        }
        if (sink_pad) gst_object_unref(sink_pad);
    }

    gst_caps_unref(caps);
}

static gboolean update_telemetry_timer(gpointer user_data) {
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    if (!app->watching) return G_SOURCE_REMOVE;

    g_mutex_lock(&app->stats_lock);
    guint64 pkts = app->rx_packets;
    guint64 cur_b = app->rx_bytes;
    guint64 delta = cur_b - app->last_rx_bytes;
    app->last_rx_bytes = cur_b;
    double kbps = (delta * 8.0) / 0.4 / 1000.0; /* intervalo de 400ms */
    double fps = app->current_fps;
    double drop = app->drop_rate;
    gboolean v_ok = app->video_linked;
    gboolean a_ok = app->audio_linked;
    g_mutex_unlock(&app->stats_lock);

    gchar *s_fps = g_strdup_printf("FPS: %.1f (drop: %.1f)", fps, drop);
    gtk_label_set_text(GTK_LABEL(app->lbl_fps), s_fps);
    g_free(s_fps);

    gchar *s_br = g_strdup_printf("Taxa: %.0f kbps", kbps);
    gtk_label_set_text(GTK_LABEL(app->lbl_bitrate), s_br);
    g_free(s_br);

    gchar *s_pk = g_strdup_printf("Pacotes: %llu", (unsigned long long)pkts);
    gtk_label_set_text(GTK_LABEL(app->lbl_packets), s_pk);
    g_free(s_pk);

    if (v_ok && a_ok) {
        gtk_label_set_text(GTK_LABEL(app->lbl_av_state), "Video + Audio OK");
        edu_set_status_class(app->lbl_av_state, "edu-status-ok");
    } else if (v_ok) {
        gtk_label_set_text(GTK_LABEL(app->lbl_av_state), "Video OK (sem audio)");
        edu_set_status_class(app->lbl_av_state, "edu-status-info");
    } else if (pkts > 0) {
        gtk_label_set_text(GTK_LABEL(app->lbl_av_state), "Sincronizando quadro-chave...");
        edu_set_status_class(app->lbl_av_state, "edu-status-info");
    } else {
        gtk_label_set_text(GTK_LABEL(app->lbl_av_state), "Aguardando pacotes UDP...");
        edu_set_status_class(app->lbl_av_state, "edu-status-muted");
    }

    if (v_ok && app->video_widget && !gtk_widget_get_visible(app->video_widget)) {
        gtk_widget_hide(app->placeholder_box);
        gtk_widget_show(app->video_widget);
    }

    return G_SOURCE_CONTINUE;
}

static gboolean bus_watch_cb(GstBus *bus, GstMessage *msg, gpointer user_data) {
    (void)bus;
    EduAlunoApp *app = (EduAlunoApp *)user_data;

    switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR: {
            GError *err = NULL;
            gchar *dbg = NULL;
            gst_message_parse_error(msg, &err, &dbg);
            gchar *txt = g_strdup_printf("Erro no reprodutor: %s", err ? err->message : "desconhecido");
            gtk_label_set_text(GTK_LABEL(app->lbl_status), txt);
            edu_set_status_class(app->lbl_status, "edu-status-err");
            g_printerr("[Aluno] %s (%s)\n", txt, dbg ? dbg : "");
            g_free(txt);
            if (err) g_error_free(err);
            g_free(dbg);
            leave_class(NULL, app);
            break;
        }
        case GST_MESSAGE_EOS:
            gtk_label_set_text(GTK_LABEL(app->lbl_status), "Transmissao encerrada (EOS).");
            edu_set_status_class(app->lbl_status, "edu-status-muted");
            leave_class(NULL, app);
            break;
        default:
            break;
    }
    return TRUE;
}

static void discover_class_cb(GtkButton *btn, gpointer user_data) {
    (void)btn;
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    const gchar *host = gtk_entry_get_text(GTK_ENTRY(app->entry_host));
    if (!host || !host[0]) host = EDU_DEFAULT_HOST;
    int sport = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_signal_port));

    char resp[512];
    if (!edu_tcp_request(host, sport, "INFO\n", resp, sizeof(resp))) {
        gchar *err = g_strdup_printf("Servico EduStream nao encontrado em %s:%d.", host, sport);
        gtk_label_set_text(GTK_LABEL(app->lbl_class_banner), err);
        edu_set_status_class(app->lbl_class_banner, "edu-status-err");
        g_free(err);
        return;
    }

    if (strncmp(resp, "LIVE|", 5) == 0) {
        gchar **p = g_strsplit(resp + 5, "|", 7);
        gchar *msg = g_strdup_printf(
            "AULA AO VIVO: %s  |  %s  |  %s @ %s fps (%s kbps)  |  %s aluno(s) assistindo",
            p[0] ? p[0] : "Aula", p[1] ? p[1] : "Professor",
            p[2] ? p[2] : "-", p[3] ? p[3] : "-", p[4] ? p[4] : "-",
            p[6] ? p[6] : "0"
        );
        gtk_label_set_text(GTK_LABEL(app->lbl_class_banner), msg);
        edu_set_status_class(app->lbl_class_banner, "edu-status-ok");
        g_free(msg);
        g_strfreev(p);
    } else {
        gtk_label_set_text(GTK_LABEL(app->lbl_class_banner),
                           "Servico EduStream conectado, mas o Professor ainda nao iniciou a aula.");
        edu_set_status_class(app->lbl_class_banner, "edu-status-info");
    }
}

static void on_volume_changed(GtkRange *range, gpointer user_data) {
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    if (app->vol_elem) {
        double v = gtk_range_get_value(range) / 100.0;
        g_object_set(app->vol_elem, "volume", v, NULL);
    }
}

static void on_mute_clicked(GtkButton *btn, gpointer user_data) {
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    app->muted = !app->muted;
    if (app->vol_elem) {
        g_object_set(app->vol_elem, "mute", app->muted, NULL);
    }
    gtk_button_set_label(btn, app->muted ? "Ativar Som" : "Mutar");
}

static void set_controls_sensitive(EduAlunoApp *app, gboolean idle) {
    gtk_widget_set_sensitive(app->combo_mode, idle);
    gtk_widget_set_sensitive(app->entry_host, idle);
    gtk_widget_set_sensitive(app->spin_signal_port, idle && gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_mode)) == 0);
    gtk_widget_set_sensitive(app->spin_udp_port, idle);
    gtk_widget_set_sensitive(app->combo_buffer, idle);
    gtk_widget_set_sensitive(app->btn_join, idle);
    gtk_widget_set_sensitive(app->btn_leave, !idle);
}

static void leave_class(GtkButton *btn, gpointer user_data) {
    (void)btn;
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    if (!app->watching && !app->pipeline) return;

    if (app->ui_timer_id > 0) {
        g_source_remove(app->ui_timer_id);
        app->ui_timer_id = 0;
    }
    if (app->bus_watch_id > 0) {
        g_source_remove(app->bus_watch_id);
        app->bus_watch_id = 0;
    }

    if (app->pipeline) {
        gst_element_set_state(app->pipeline, GST_STATE_NULL);
        if (app->video_widget) {
            gtk_container_remove(GTK_CONTAINER(app->video_stage), app->video_widget);
            app->video_widget = NULL;
        }
        gst_object_unref(app->pipeline);
        app->pipeline = NULL;
        app->q_vid = NULL;
        app->q_aud = NULL;
        app->aconv = NULL;
        app->vol_elem = NULL;
    }

    if (app->joined_server) {
        char req[64], resp[64];
        snprintf(req, sizeof(req), "LEAVE|%d\n", app->active_udp_port);
        edu_tcp_request(app->active_host, app->active_signal_port, req, resp, sizeof(resp));
        app->joined_server = FALSE;
    }

    app->watching = FALSE;
    gtk_widget_show(app->placeholder_box);
    set_controls_sensitive(app, TRUE);

    gtk_label_set_text(GTK_LABEL(app->lbl_badge), "DESCONECTADO");
    edu_set_badge_class(app->lbl_badge, "edu-badge-off");
    gtk_label_set_text(GTK_LABEL(app->lbl_fps), "FPS: 0.0");
    gtk_label_set_text(GTK_LABEL(app->lbl_bitrate), "Taxa: 0 kbps");
    gtk_label_set_text(GTK_LABEL(app->lbl_packets), "Pacotes: 0");
    gtk_label_set_text(GTK_LABEL(app->lbl_av_state), "Parado");
    edu_set_status_class(app->lbl_av_state, "edu-status-muted");

    if (btn != NULL) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Voce saiu da aula.");
        edu_set_status_class(app->lbl_status, "edu-status-muted");
    }
}

static void join_class(GtkButton *btn, gpointer user_data) {
    (void)btn;
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    if (app->watching) return;

    int mode = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_mode)); /* 0 = Servidor, 1 = UDP Direto */
    const gchar *host = gtk_entry_get_text(GTK_ENTRY(app->entry_host));
    if (!host || !host[0]) host = EDU_DEFAULT_HOST;
    int signal_port = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_signal_port));
    int local_udp_port = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_udp_port));

    int buf_ms = 200;
    int bidx = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_buffer));
    if (bidx == 0) buf_ms = 80;
    else if (bidx == 2) buf_ms = 400;

    /* 1) Sinalizacao TCP se modo = Via Servidor EduStream */
    app->joined_server = FALSE;
    if (mode == 0) {
        char req[64], resp[512];
        snprintf(req, sizeof(req), "JOIN|%d\n", local_udp_port);
        if (!edu_tcp_request(host, signal_port, req, resp, sizeof(resp)) || strncmp(resp, "JOINED", 6) != 0) {
            gchar *err = g_strdup_printf("Nao foi possivel ingressar no Servico EduStream (%s:%d).", host, signal_port);
            gtk_label_set_text(GTK_LABEL(app->lbl_status), err);
            edu_set_status_class(app->lbl_status, "edu-status-err");
            g_free(err);
            return;
        }
        app->joined_server = TRUE;
        snprintf(app->active_host, sizeof(app->active_host), "%s", host);
        app->active_signal_port = signal_port;
        app->active_udp_port = local_udp_port;

        const char *sep = strchr(resp, '|');
        if (sep) {
            gchar **p = g_strsplit(sep + 1, "|", 6);
            gchar *banner = g_strdup_printf("Assistindo: %s  |  %s  |  %s @ %s fps (%s kbps)",
                                            p[0] ? p[0] : "Aula", p[1] ? p[1] : "Professor",
                                            p[2] ? p[2] : "-", p[3] ? p[3] : "-", p[4] ? p[4] : "-");
            gtk_label_set_text(GTK_LABEL(app->lbl_class_banner), banner);
            edu_set_status_class(app->lbl_class_banner, "edu-status-ok");
            g_free(banner);
            g_strfreev(p);
        }
    } else {
        gchar *banner = g_strdup_printf("Modo Escuta Direta UDP na porta %d (aguardando fluxo MPEG-TS)", local_udp_port);
        gtk_label_set_text(GTK_LABEL(app->lbl_class_banner), banner);
        edu_set_status_class(app->lbl_class_banner, "edu-status-info");
        g_free(banner);
    }

    /* Reset metricas */
    g_mutex_lock(&app->stats_lock);
    app->rx_packets = 0;
    app->rx_bytes = 0;
    app->last_rx_bytes = 0;
    app->current_fps = 0.0;
    app->avg_fps = 0.0;
    app->drop_rate = 0.0;
    app->video_linked = FALSE;
    app->audio_linked = FALSE;
    g_mutex_unlock(&app->stats_lock);

    /* 2) Monta Pipeline Reprodutor GStreamer (UDP -> MPEG-TS Demux -> Video + Audio) */
    app->pipeline = gst_pipeline_new("edustream-aluno-pipeline");
    GstElement *udpsrc = gst_element_factory_make("udpsrc", "udpsrc");
    GstElement *q_net = gst_element_factory_make("queue", "q_net");
    GstElement *demux = gst_element_factory_make("tsdemux", "demux");

    /* Ramo de video */
    app->q_vid = gst_element_factory_make("queue", "q_vid");
    GstElement *h264parse = gst_element_factory_make("h264parse", "h264parse");
    GstElement *vdec = gst_element_factory_make("avdec_h264", "vdec");
    GstElement *vconv = gst_element_factory_make("videoconvert", "vconv");
    GstElement *vsink_inner = gst_element_factory_make("gtksink", "vsink_inner");
    gboolean has_gtksink = (vsink_inner != NULL);
    if (!vsink_inner) {
        vsink_inner = gst_element_factory_make("autovideosink", "vsink_inner");
    }
    GstElement *fps_sink = gst_element_factory_make("fpsdisplaysink", "fps_sink");

    /* Ramo de audio */
    app->q_aud = gst_element_factory_make("queue", "q_aud");
    GstElement *adec = gst_element_factory_make("decodebin", "adec");
    app->aconv = gst_element_factory_make("audioconvert", "aconv");
    GstElement *aresamp = gst_element_factory_make("audioresample", "aresamp");
    app->vol_elem = gst_element_factory_make("volume", "vol");
    GstElement *asink = edu_create_audio_sink();

    if (!app->pipeline || !udpsrc || !q_net || !demux || !app->q_vid || !h264parse ||
        !vdec || !vconv || !vsink_inner || !fps_sink ||
        !app->q_aud || !adec || !app->aconv || !aresamp || !app->vol_elem || !asink) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Falha ao criar elementos GStreamer do reprodutor.");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        if (app->pipeline) { gst_object_unref(app->pipeline); app->pipeline = NULL; }
        leave_class(NULL, app);
        return;
    }

    g_object_set(udpsrc,
                 "address", "0.0.0.0",
                 "port", local_udp_port,
                 "buffer-size", 1048576,
                 NULL);
    g_object_set(q_net,
                 "max-size-time", (guint64)buf_ms * GST_MSECOND * 4,
                 "leaky", 2,
                 NULL);
    g_object_set(app->q_vid, "leaky", 2, "max-size-buffers", 30, NULL);
    /* Sem leaky no audio para reproducao limpa sem estalos! */
    g_object_set(app->q_aud, "max-size-time", (guint64)500 * GST_MSECOND, "max-size-buffers", 0, "max-size-bytes", 0, NULL);

    if (has_gtksink) {
        g_object_set(vsink_inner, "sync", FALSE, "async", FALSE, "force-aspect-ratio", TRUE, NULL);
    }
    g_object_set(fps_sink,
                 "video-sink", vsink_inner,
                 "text-overlay", FALSE,
                 "signal-fps-measurements", TRUE,
                 "sync", FALSE,
                 NULL);
    g_signal_connect(fps_sink, "fps-measurements", G_CALLBACK(fps_measurements_cb), app);

    double vol_val = gtk_range_get_value(GTK_RANGE(app->scale_volume)) / 100.0;
    g_object_set(app->vol_elem, "volume", vol_val, "mute", app->muted, NULL);
    g_object_set(asink, "sync", FALSE, "async", FALSE, NULL);

    /* Adiciona todos os elementos e liga as partes estaticas */
    gst_bin_add_many(GST_BIN(app->pipeline),
                     udpsrc, q_net, demux,
                     app->q_vid, h264parse, vdec, vconv, fps_sink,
                     app->q_aud, adec, app->aconv, aresamp, app->vol_elem, asink,
                     NULL);

    gboolean ok = gst_element_link_many(udpsrc, q_net, demux, NULL) &&
                  gst_element_link_many(app->q_vid, h264parse, vdec, vconv, fps_sink, NULL) &&
                  gst_element_link(app->q_aud, adec) &&
                  gst_element_link_many(app->aconv, aresamp, app->vol_elem, asink, NULL);

    if (!ok) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Falha ao conectar pipeline do reprodutor.");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        leave_class(NULL, app);
        return;
    }

    /* Probe no udpsrc para contar pacotes/kbps */
    GstPad *udp_src_pad = gst_element_get_static_pad(udpsrc, "src");
    if (udp_src_pad) {
        gst_pad_add_probe(udp_src_pad, GST_PAD_PROBE_TYPE_BUFFER, udpsrc_probe_cb, app, NULL);
        gst_object_unref(udp_src_pad);
    }

    /* Conexoes dinamicas (pads "sometimes" de tsdemux e decodebin) */
    g_signal_connect(demux, "pad-added", G_CALLBACK(tsdemux_pad_added_cb), app);
    g_signal_connect(adec, "pad-added", G_CALLBACK(audio_decode_pad_added_cb), app);

    /* Embute o widget de video na tela do aluno (thread principal GTK) */
    if (has_gtksink) {
        GtkWidget *w = NULL;
        g_object_get(vsink_inner, "widget", &w, NULL);
        if (w) {
            app->video_widget = w;
            gtk_widget_set_hexpand(w, TRUE);
            gtk_widget_set_vexpand(w, TRUE);
            gtk_box_pack_start(GTK_BOX(app->video_stage), w, TRUE, TRUE, 0);
            gtk_widget_hide(w); /* mostra assim que o video sincronizar */
        }
    }

    GstBus *bus = gst_element_get_bus(app->pipeline);
    app->bus_watch_id = gst_bus_add_watch(bus, bus_watch_cb, app);
    gst_object_unref(bus);

    GstStateChangeReturn ret = gst_element_set_state(app->pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Erro ao iniciar reprodutor (porta UDP em uso?).");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        leave_class(NULL, app);
        return;
    }

    app->watching = TRUE;
    app->ui_timer_id = g_timeout_add(400, update_telemetry_timer, app);
    set_controls_sensitive(app, FALSE);

    gtk_label_set_text(GTK_LABEL(app->lbl_badge), "ASSISTINDO");
    edu_set_badge_class(app->lbl_badge, "edu-badge-ok");

    gchar *st = g_strdup_printf("Recebendo fluxo na porta UDP %d (buffer: %d ms).", local_udp_port, buf_ms);
    gtk_label_set_text(GTK_LABEL(app->lbl_status), st);
    edu_set_status_class(app->lbl_status, "edu-status-ok");
    g_free(st);
}

static void toggle_theme(GtkButton *btn, gpointer user_data) {
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    app->dark_mode = !app->dark_mode;
    edu_apply_theme(app->dark_mode);
    gtk_button_set_label(btn, app->dark_mode ? "Tema Claro" : "Tema Escuro");
}

static void toggle_fullscreen(GtkButton *btn, gpointer user_data) {
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    app->fullscreen = !app->fullscreen;
    if (app->fullscreen) {
        gtk_window_fullscreen(GTK_WINDOW(app->window));
        gtk_button_set_label(btn, "Sair Tela Cheia");
    } else {
        gtk_window_unfullscreen(GTK_WINDOW(app->window));
        gtk_button_set_label(btn, "Tela Cheia");
    }
}

static void on_mode_changed(GtkComboBox *combo, gpointer user_data) {
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    gboolean via_server = (gtk_combo_box_get_active(combo) == 0);
    gtk_widget_set_sensitive(app->spin_signal_port, via_server);
    gtk_widget_set_sensitive(app->btn_discover, via_server);
    if (!via_server) {
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(app->spin_udp_port), EDU_DEFAULT_INGEST_PORT);
    } else {
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(app->spin_udp_port), EDU_DEFAULT_CLIENT_PORT);
    }
}

static void on_destroy(GtkWidget *w, gpointer user_data) {
    (void)w;
    EduAlunoApp *app = (EduAlunoApp *)user_data;
    leave_class(NULL, app);
    gtk_main_quit();
}

static void add_student_row(GtkWidget *grid, int row, const char *label_txt, GtkWidget *field) {
    GtkWidget *lbl = gtk_label_new(label_txt);
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    edu_add_class(lbl, "edu-field-label");
    gtk_widget_set_hexpand(field, TRUE);
    gtk_grid_attach(GTK_GRID(grid), lbl, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), field, 1, row, 1, 1);
}

int main(int argc, char *argv[]) {
    edu_net_init();
    gst_init(&argc, &argv);
    gtk_init(&argc, &argv);

    EduAlunoApp app;
    memset(&app, 0, sizeof(app));
    g_mutex_init(&app.stats_lock);
    app.dark_mode = FALSE;
    edu_apply_theme(app.dark_mode);

    /* Mesmo tamanho e proporcao exatos do Professor (1080x660) */
    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "EduStream — Cliente (Aluno)");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 1080, 660);
    gtk_window_set_position(GTK_WINDOW(app.window), GTK_WIN_POS_CENTER);
    g_signal_connect(app.window, "destroy", G_CALLBACK(on_destroy), &app);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app.window), root);

    /* ---- HEADER ---- */
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    edu_add_class(header, "edu-header");
    gtk_box_pack_start(GTK_BOX(root), header, FALSE, FALSE, 0);

    GtkWidget *tbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *lt = gtk_label_new("EduStream — Sala de Aula (Aluno)");
    gtk_label_set_xalign(GTK_LABEL(lt), 0.0f);
    edu_add_class(lt, "edu-title");
    GtkWidget *ls = gtk_label_new("Cliente EduStream + Reprodutor Audio/Video em Tempo Real");
    gtk_label_set_xalign(GTK_LABEL(ls), 0.0f);
    edu_add_class(ls, "edu-subtitle");
    gtk_box_pack_start(GTK_BOX(tbox), lt, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tbox), ls, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(header), tbox, TRUE, TRUE, 0);

    gchar *ips = edu_get_local_ips();
    gchar *ip_s = g_strdup_printf("IP Aluno: %s", ips);
    GtkWidget *lip = gtk_label_new(ip_s);
    edu_add_class(lip, "edu-ip-pill");
    gtk_widget_set_valign(lip, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(header), lip, FALSE, FALSE, 0);
    g_free(ips);
    g_free(ip_s);

    app.lbl_badge = gtk_label_new("DESCONECTADO");
    edu_add_class(app.lbl_badge, "edu-badge-off");
    gtk_widget_set_valign(app.lbl_badge, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(header), app.lbl_badge, FALSE, FALSE, 0);

    app.btn_fullscreen = gtk_button_new_with_label("Tela Cheia");
    edu_add_class(app.btn_fullscreen, "edu-btn-header");
    gtk_widget_set_valign(app.btn_fullscreen, GTK_ALIGN_CENTER);
    g_signal_connect(app.btn_fullscreen, "clicked", G_CALLBACK(toggle_fullscreen), &app);
    gtk_box_pack_start(GTK_BOX(header), app.btn_fullscreen, FALSE, FALSE, 0);

    app.btn_theme = gtk_button_new_with_label("Tema Escuro");
    edu_add_class(app.btn_theme, "edu-btn-header");
    gtk_widget_set_valign(app.btn_theme, GTK_ALIGN_CENTER);
    g_signal_connect(app.btn_theme, "clicked", G_CALLBACK(toggle_theme), &app);
    gtk_box_pack_start(GTK_BOX(header), app.btn_theme, FALSE, FALSE, 0);

    /* ---- CORPO RESPONSIVO (LAYOUT GEMEOS AO PROFESSOR: 700px ESQUERDA + 350px DIREITA) ---- */
    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_container_set_border_width(GTK_CONTAINER(paned), 12);
    gtk_paned_set_position(GTK_PANED(paned), 700);
    gtk_box_pack_start(GTK_BOX(root), paned, TRUE, TRUE, 0);

    /* ESQUERDA: Palco 16:9 identico ao Professor + Barra de Som + Status */
    GtkWidget *left_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_end(left_col, 6);
    gtk_paned_pack1(GTK_PANED(paned), left_col, TRUE, FALSE);

    GtkWidget *aspect_box = gtk_aspect_frame_new(NULL, 0.5f, 0.5f, 16.0f / 9.0f, FALSE);
    gtk_frame_set_shadow_type(GTK_FRAME(aspect_box), GTK_SHADOW_NONE);
    gtk_box_pack_start(GTK_BOX(left_col), aspect_box, TRUE, TRUE, 0);

    app.video_stage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    edu_add_class(app.video_stage, "edu-video-stage");
    gtk_widget_set_size_request(app.video_stage, 480, 270);
    gtk_container_add(GTK_CONTAINER(aspect_box), app.video_stage);

    app.placeholder_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_valign(app.placeholder_box, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(app.placeholder_box, GTK_ALIGN_CENTER);
    GtkWidget *ph1 = gtk_label_new("Reprodutor de Aula EduStream (16:9)");
    edu_add_class(ph1, "edu-video-placeholder-title");
    GtkWidget *ph2 = gtk_label_new("Informe o IP do servidor ao lado e clique em \"Acessar Aula\".");
    edu_add_class(ph2, "edu-video-placeholder-sub");
    gtk_box_pack_start(GTK_BOX(app.placeholder_box), ph1, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app.placeholder_box), ph2, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app.video_stage), app.placeholder_box, TRUE, TRUE, 0);

    /* Barra de som e estado rapido sob o video (mesma altura da barra do Professor!) */
    GtkWidget *foot_card = edu_create_card(NULL, NULL);
    GtkWidget *foot_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(foot_card), foot_row, FALSE, FALSE, 0);

    app.btn_mute = gtk_button_new_with_label("Mutar");
    g_signal_connect(app.btn_mute, "clicked", G_CALLBACK(on_mute_clicked), &app);

    GtkWidget *l_vol = gtk_label_new("Volume:");
    edu_add_class(l_vol, "edu-field-label");
    app.scale_volume = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 5);
    gtk_range_set_value(GTK_RANGE(app.scale_volume), 80);
    gtk_scale_set_draw_value(GTK_SCALE(app.scale_volume), FALSE);
    gtk_widget_set_size_request(app.scale_volume, 120, -1);
    g_signal_connect(app.scale_volume, "value-changed", G_CALLBACK(on_volume_changed), &app);

    app.lbl_av_state = gtk_label_new("Parado");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_av_state), 1.0f);
    edu_add_class(app.lbl_av_state, "edu-status-muted");

    gtk_box_pack_start(GTK_BOX(foot_row), app.btn_mute, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(foot_row), l_vol, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(foot_row), app.scale_volume, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(foot_row), app.lbl_av_state, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(left_col), foot_card, FALSE, FALSE, 0);

    app.lbl_status = gtk_label_new("Pronto para acessar a aula.");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_status), 0.0f);
    edu_add_class(app.lbl_status, "edu-status-muted");
    gtk_box_pack_start(GTK_BOX(left_col), app.lbl_status, FALSE, FALSE, 0);

    /* DIREITA: Barra lateral 340px com Scroll + botoes fixos no rodape (identico ao Professor!) */
    GtkWidget *right_outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_size_request(right_outer, 340, -1);
    gtk_widget_set_margin_start(right_outer, 6);
    gtk_paned_pack2(GTK_PANED(paned), right_outer, FALSE, FALSE);

    GtkWidget *sw_right = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw_right), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_box_pack_start(GTK_BOX(right_outer), sw_right, TRUE, TRUE, 0);

    GtkWidget *right_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(sw_right), right_col);

    /* Card 1: Aula Detectada */
    GtkWidget *c_info = edu_create_card("1. Aula Disponivel", NULL);
    app.lbl_class_banner = gtk_label_new("Clique em \"Buscar Aula\" para consultar o servidor ou \"Acessar Aula\" diretamente.");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_class_banner), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(app.lbl_class_banner), TRUE);
    edu_add_class(app.lbl_class_banner, "edu-status-info");
    gtk_box_pack_start(GTK_BOX(c_info), app.lbl_class_banner, FALSE, FALSE, 0);

    app.btn_discover = gtk_button_new_with_label("Buscar Aula no Servidor");
    g_signal_connect(app.btn_discover, "clicked", G_CALLBACK(discover_class_cb), &app);
    gtk_box_pack_start(GTK_BOX(c_info), app.btn_discover, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(right_col), c_info, FALSE, FALSE, 0);

    /* Card 2: Conexao e Buffer */
    GtkWidget *c_conn = edu_create_card("2. Conexao e Recebimento", NULL);
    GtkWidget *g_conn = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g_conn), 7);
    gtk_grid_set_column_spacing(GTK_GRID(g_conn), 10);

    app.combo_mode = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_mode), "Via Servico EduStream");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_mode), "Escuta Direta UDP");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_mode), 0);
    g_signal_connect(app.combo_mode, "changed", G_CALLBACK(on_mode_changed), &app);

    app.entry_host = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(app.entry_host), EDU_DEFAULT_HOST);

    app.spin_signal_port = gtk_spin_button_new_with_range(1024, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_signal_port), EDU_DEFAULT_SIGNAL_PORT);

    app.spin_udp_port = gtk_spin_button_new_with_range(1024, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_udp_port), EDU_DEFAULT_CLIENT_PORT);

    app.combo_buffer = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_buffer), "80 ms (Ultra-baixa)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_buffer), "200 ms (Equilibrado)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_buffer), "400 ms (Anti-jitter)");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_buffer), 1);

    add_student_row(g_conn, 0, "Modo:", app.combo_mode);
    add_student_row(g_conn, 1, "IP Servidor:", app.entry_host);
    add_student_row(g_conn, 2, "Porta TCP:", app.spin_signal_port);
    add_student_row(g_conn, 3, "Porta UDP:", app.spin_udp_port);
    add_student_row(g_conn, 4, "Buffer:", app.combo_buffer);
    gtk_box_pack_start(GTK_BOX(c_conn), g_conn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right_col), c_conn, FALSE, FALSE, 0);

    /* Card 3: Telemetria em Tempo Real */
    GtkWidget *c_tel = edu_create_card("3. Telemetria em Tempo Real", NULL);
    app.lbl_fps = gtk_label_new("FPS: 0.0 (drop: 0.0)");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_fps), 0.0f);
    edu_add_class(app.lbl_fps, "edu-field-label");
    app.lbl_bitrate = gtk_label_new("Taxa: 0 kbps");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_bitrate), 0.0f);
    edu_add_class(app.lbl_bitrate, "edu-field-label");
    app.lbl_packets = gtk_label_new("Pacotes: 0");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_packets), 0.0f);
    edu_add_class(app.lbl_packets, "edu-field-label");

    gtk_box_pack_start(GTK_BOX(c_tel), app.lbl_fps, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(c_tel), app.lbl_bitrate, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(c_tel), app.lbl_packets, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right_col), c_tel, FALSE, FALSE, 0);

    /* Botoes fixos no rodape da barra lateral */
    GtkWidget *btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    app.btn_join = gtk_button_new_with_label("Acessar Aula");
    edu_add_class(app.btn_join, "edu-btn-primary");
    g_signal_connect(app.btn_join, "clicked", G_CALLBACK(join_class), &app);

    app.btn_leave = gtk_button_new_with_label("Sair da Aula");
    edu_add_class(app.btn_leave, "edu-btn-danger");
    gtk_widget_set_sensitive(app.btn_leave, FALSE);
    g_signal_connect(app.btn_leave, "clicked", G_CALLBACK(leave_class), &app);

    gtk_box_pack_start(GTK_BOX(btn_box), app.btn_join, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(btn_box), app.btn_leave, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(right_outer), btn_box, FALSE, FALSE, 2);

    /* Argumentos CLI opcionais */
    gboolean autostart = FALSE;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--autostart") == 0 || strcmp(argv[i], "-a") == 0) {
            autostart = TRUE;
        } else if (strncmp(argv[i], "--ip=", 5) == 0) {
            gtk_entry_set_text(GTK_ENTRY(app.entry_host), argv[i] + 5);
        } else if (strncmp(argv[i], "--port=", 7) == 0) {
            gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_udp_port), atoi(argv[i] + 7));
        }
    }

    gtk_widget_show_all(app.window);
    if (autostart) {
        join_class(NULL, &app);
    }

    gtk_main();
    g_mutex_clear(&app.stats_lock);
    edu_net_cleanup();
    return 0;
}
