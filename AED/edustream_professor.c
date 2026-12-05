#include "edustream_common.h"
#include <time.h>

typedef struct {
    GtkWidget *window;
    GtkWidget *lbl_badge;
    GtkWidget *lbl_timer;
    GtkWidget *btn_theme;

    /* Area de preview de video */
    GtkWidget *video_stage;
    GtkWidget *placeholder_box;
    GtkWidget *preview_widget;

    /* Controles rapidos ao vivo */
    GtkWidget *btn_mute_mic;
    GtkWidget *scale_mic_gain;
    GtkWidget *btn_toggle_cam;
    GtkWidget *lbl_pipeline_info;

    /* Formulario lateral */
    GtkWidget *entry_title;
    GtkWidget *entry_teacher;
    GtkWidget *combo_mode;
    GtkWidget *entry_host;
    GtkWidget *spin_signal_port;
    GtkWidget *spin_udp_port;
    GtkWidget *combo_vsrc;
    GtkWidget *combo_asrc;
    GtkWidget *combo_res;
    GtkWidget *combo_fps;
    GtkWidget *combo_bitrate;
    GtkWidget *btn_start;
    GtkWidget *btn_stop;
    GtkWidget *lbl_status;

    /* GStreamer */
    GstElement *pipeline;
    GstElement *vol_elem;
    GstElement *vbal_elem;
    guint bus_watch_id;
    guint timer_id;

    gboolean dark_mode;
    gboolean streaming;
    gboolean mic_muted;
    gboolean cam_blacked;
    gboolean registered_on_server;
    char active_host[128];
    int active_signal_port;
    time_t started_at;
} EduProfessorApp;

static void stop_class(GtkButton *btn, gpointer user_data);

static void set_form_sensitive(EduProfessorApp *app, gboolean sens) {
    gtk_widget_set_sensitive(app->entry_title, sens);
    gtk_widget_set_sensitive(app->entry_teacher, sens);
    gtk_widget_set_sensitive(app->combo_mode, sens);
    gtk_widget_set_sensitive(app->entry_host, sens);
    gtk_widget_set_sensitive(app->spin_signal_port, sens);
    gtk_widget_set_sensitive(app->spin_udp_port, sens);
    gtk_widget_set_sensitive(app->combo_vsrc, sens);
    gtk_widget_set_sensitive(app->combo_asrc, sens);
    gtk_widget_set_sensitive(app->combo_res, sens);
    gtk_widget_set_sensitive(app->combo_fps, sens);
    gtk_widget_set_sensitive(app->combo_bitrate, sens);
    gtk_widget_set_sensitive(app->btn_start, sens);
    gtk_widget_set_sensitive(app->btn_stop, !sens);
    gtk_widget_set_sensitive(app->btn_mute_mic, !sens && app->vol_elem != NULL);
    gtk_widget_set_sensitive(app->btn_toggle_cam, !sens && app->vbal_elem != NULL);
}

static gboolean update_timer_cb(gpointer user_data) {
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    if (!app->streaming) return G_SOURCE_REMOVE;

    long elapsed = (long)(time(NULL) - app->started_at);
    if (elapsed < 0) elapsed = 0;
    gchar *t = g_strdup_printf("%02ld:%02ld:%02ld", elapsed / 3600, (elapsed % 3600) / 60, elapsed % 60);
    gtk_label_set_text(GTK_LABEL(app->lbl_timer), t);
    g_free(t);
    return G_SOURCE_CONTINUE;
}

static gboolean bus_watch_cb(GstBus *bus, GstMessage *msg, gpointer user_data) {
    (void)bus;
    EduProfessorApp *app = (EduProfessorApp *)user_data;

    switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR: {
            GError *err = NULL;
            gchar *dbg = NULL;
            gst_message_parse_error(msg, &err, &dbg);
            gchar *txt = g_strdup_printf("Erro na pipeline: %s", err ? err->message : "desconhecido");
            gtk_label_set_text(GTK_LABEL(app->lbl_status), txt);
            edu_set_status_class(app->lbl_status, "edu-status-err");
            g_printerr("[Professor] %s (%s)\n", txt, dbg ? dbg : "");
            g_free(txt);
            if (err) g_error_free(err);
            g_free(dbg);
            stop_class(NULL, app);
            break;
        }
        case GST_MESSAGE_EOS:
            gtk_label_set_text(GTK_LABEL(app->lbl_status), "Fim do fluxo (EOS).");
            edu_set_status_class(app->lbl_status, "edu-status-muted");
            stop_class(NULL, app);
            break;
        default:
            break;
    }
    return TRUE;
}

static void on_mic_gain_changed(GtkRange *range, gpointer user_data) {
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    if (app->vol_elem) {
        double gain = gtk_range_get_value(range) / 100.0;
        g_object_set(app->vol_elem, "volume", gain, NULL);
    }
}

static void toggle_mic_cb(GtkButton *btn, gpointer user_data) {
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    if (!app->vol_elem) return;
    app->mic_muted = !app->mic_muted;
    g_object_set(app->vol_elem, "mute", app->mic_muted, NULL);
    gtk_button_set_label(btn, app->mic_muted ? "Ativar Mic" : "Mutar Mic");
}

static void toggle_cam_cb(GtkButton *btn, gpointer user_data) {
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    if (!app->vbal_elem) return;
    app->cam_blacked = !app->cam_blacked;
    if (app->cam_blacked) {
        g_object_set(app->vbal_elem, "brightness", -1.0, "contrast", 0.0, NULL);
        gtk_button_set_label(btn, "Reativar Camera");
    } else {
        g_object_set(app->vbal_elem, "brightness", 0.0, "contrast", 1.0, NULL);
        gtk_button_set_label(btn, "Pausar Camera");
    }
}

static void stop_class(GtkButton *btn, gpointer user_data) {
    (void)btn;
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    if (!app->streaming && !app->pipeline) return;

    if (app->timer_id > 0) {
        g_source_remove(app->timer_id);
        app->timer_id = 0;
    }
    if (app->bus_watch_id > 0) {
        g_source_remove(app->bus_watch_id);
        app->bus_watch_id = 0;
    }

    if (app->pipeline) {
        gst_element_set_state(app->pipeline, GST_STATE_NULL);
        if (app->preview_widget) {
            gtk_container_remove(GTK_CONTAINER(app->video_stage), app->preview_widget);
            app->preview_widget = NULL;
        }
        gst_object_unref(app->pipeline);
        app->pipeline = NULL;
        app->vol_elem = NULL;
        app->vbal_elem = NULL;
    }

    if (app->registered_on_server) {
        char resp[64];
        edu_tcp_request(app->active_host, app->active_signal_port, "UNREGISTER\n", resp, sizeof(resp));
        app->registered_on_server = FALSE;
    }

    app->streaming = FALSE;
    app->mic_muted = FALSE;
    app->cam_blacked = FALSE;
    gtk_button_set_label(GTK_BUTTON(app->btn_mute_mic), "Mutar Mic");
    gtk_button_set_label(GTK_BUTTON(app->btn_toggle_cam), "Pausar Camera");
    gtk_label_set_text(GTK_LABEL(app->lbl_timer), "00:00:00");
    gtk_label_set_text(GTK_LABEL(app->lbl_badge), "OFFLINE");
    edu_set_badge_class(app->lbl_badge, "edu-badge-off");
    gtk_label_set_text(GTK_LABEL(app->lbl_pipeline_info), "Pipeline parada.");

    gtk_widget_show(app->placeholder_box);
    set_form_sensitive(app, TRUE);

    if (btn != NULL) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Aula encerrada.");
        edu_set_status_class(app->lbl_status, "edu-status-muted");
    }
}

static void start_class(GtkButton *btn, gpointer user_data) {
    (void)btn;
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    if (app->streaming) return;

    const gchar *title = gtk_entry_get_text(GTK_ENTRY(app->entry_title));
    const gchar *teacher = gtk_entry_get_text(GTK_ENTRY(app->entry_teacher));
    if (btn != NULL) {
        gchar *t_chk = g_strstrip(g_strdup(title ? title : ""));
        gboolean t_empty = (t_chk[0] == '\0');
        g_free(t_chk);
        if (t_empty) {
            gtk_label_set_text(GTK_LABEL(app->lbl_status), "Informe o titulo da aula antes de iniciar.");
            edu_set_status_class(app->lbl_status, "edu-status-err");
            gtk_widget_grab_focus(app->entry_title);
            return;
        }
        gchar *p_chk = g_strstrip(g_strdup(teacher ? teacher : ""));
        gboolean p_empty = (p_chk[0] == '\0');
        g_free(p_chk);
        if (p_empty) {
            gtk_label_set_text(GTK_LABEL(app->lbl_status), "Informe o nome do professor antes de iniciar.");
            edu_set_status_class(app->lbl_status, "edu-status-err");
            gtk_widget_grab_focus(app->entry_teacher);
            return;
        }
    }
    if (!title || !title[0]) title = "Aula Ao Vivo";
    if (!teacher || !teacher[0]) teacher = "Professor";
    const gchar *host = gtk_entry_get_text(GTK_ENTRY(app->entry_host));
    if (!host || !host[0]) host = EDU_DEFAULT_HOST;

    int mode = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_mode)); /* 0 = Servidor, 1 = Direto */
    int signal_port = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_signal_port));
    int udp_port = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_udp_port));

    int vsrc_mode = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_vsrc));
    int asrc_mode = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_asrc));

    int width = 640, height = 360;
    int res_idx = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_res));
    if (res_idx == 1) { width = 854; height = 480; }
    else if (res_idx == 2) { width = 1280; height = 720; }

    int fps = 25;
    int fps_idx = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_fps));
    if (fps_idx == 0) fps = 15;
    else if (fps_idx == 2) fps = 30;

    int bitrate = 800;
    int br_idx = gtk_combo_box_get_active(GTK_COMBO_BOX(app->combo_bitrate));
    if (br_idx == 0) bitrate = 500;
    else if (br_idx == 2) bitrate = 1500;
    else if (br_idx == 3) bitrate = 2500;

    gboolean has_audio = (asrc_mode != 2);

    /* 1) Se modo = Via Servidor EduStream, registra aula via TCP */
    app->registered_on_server = FALSE;
    int target_udp_port = udp_port;
    if (mode == 0) {
        char req[512], resp[128];
        snprintf(req, sizeof(req), "REGISTER|%s|%s|%dx%d|%d|%d|%d\n",
                 title, teacher, width, height, fps, bitrate, has_audio ? 1 : 0);
        if (!edu_tcp_request(host, signal_port, req, resp, sizeof(resp)) || strncmp(resp, "OK|", 3) != 0) {
            gchar *err = g_strdup_printf("Nao foi possivel conectar ao Servico EduStream em %s:%d.", host, signal_port);
            gtk_label_set_text(GTK_LABEL(app->lbl_status), err);
            edu_set_status_class(app->lbl_status, "edu-status-err");
            g_free(err);
            return;
        }
        int srv_port = atoi(resp + 3);
        if (srv_port > 0) target_udp_port = srv_port;
        app->registered_on_server = TRUE;
        snprintf(app->active_host, sizeof(app->active_host), "%s", host);
        app->active_signal_port = signal_port;
    }

    /* 2) Monta Pipeline GStreamer (Video + Preview Local + Audio -> MPEG-TS -> UDP) */
    app->pipeline = gst_pipeline_new("edustream-professor-pipeline");

    gboolean v_fallback = FALSE;
    GstElement *vsrc = edu_create_video_source(vsrc_mode, &v_fallback);
    GstElement *vconv_in = gst_element_factory_make("videoconvert", "vconv_in");
    GstElement *vcrop = gst_element_factory_make("aspectratiocrop", "vcrop"); /* recorta 4:3 -> 16:9 sem barras pretas! */
    GstElement *vscale = gst_element_factory_make("videoscale", "vscale");
    GstElement *vrate = gst_element_factory_make("videorate", "vrate");
    GstElement *vcaps = gst_element_factory_make("capsfilter", "vcaps");
    GstElement *vbal = gst_element_factory_make("videobalance", "vbal");
    GstElement *vtee = gst_element_factory_make("tee", "vtee");

    /* Ramo 1: Preview local embutido */
    GstElement *q_prev = gst_element_factory_make("queue", "q_prev");
    GstElement *vconv_prev = gst_element_factory_make("videoconvert", "vconv_prev");
    GstElement *vsink_prev = gst_element_factory_make("gtksink", "vsink_prev");
    gboolean has_gtksink = (vsink_prev != NULL);
    if (!vsink_prev) {
        vsink_prev = gst_element_factory_make("fakesink", "vsink_prev");
    }

    /* Ramo 2: Codificacao H.264 -> MPEG-TS */
    GstElement *q_enc = gst_element_factory_make("queue", "q_enc");
    GstElement *vconv_enc = gst_element_factory_make("videoconvert", "vconv_enc");
    GstElement *vcaps_i420 = gst_element_factory_make("capsfilter", "vcaps_i420");
    GstElement *venc = gst_element_factory_make("x264enc", "venc");
    gboolean is_x264 = (venc != NULL);
    if (!venc) {
        venc = gst_element_factory_make("openh264enc", "venc");
    }
    GstElement *vparse = gst_element_factory_make("h264parse", "vparse");
    GstElement *q_vmux = gst_element_factory_make("queue", "q_vmux");

    GstElement *mux = gst_element_factory_make("mpegtsmux", "mux");
    GstElement *udpsink = gst_element_factory_make("udpsink", "udpsink");

    if (!app->pipeline || !vsrc || !vconv_in || !vscale || !vrate || !vcaps || !vbal || !vtee ||
        !q_prev || !vconv_prev || !vsink_prev || !q_enc || !vconv_enc || !vcaps_i420 ||
        !venc || !vparse || !q_vmux || !mux || !udpsink) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Falha ao criar elementos GStreamer de video (verifique plugins x264/mpegtsmux).");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        if (vcrop) gst_object_unref(vcrop);
        if (app->pipeline) { gst_object_unref(app->pipeline); app->pipeline = NULL; }
        if (app->registered_on_server) {
            char r[32];
            edu_tcp_request(app->active_host, app->active_signal_port, "UNREGISTER\n", r, sizeof(r));
            app->registered_on_server = FALSE;
        }
        return;
    }

    if (vcrop) {
        g_object_set(vcrop, "aspect-ratio", 16, 9, NULL);
    }

    /* Propriedades de video */
    gchar *caps_s = g_strdup_printf("video/x-raw,width=%d,height=%d,framerate=%d/1,pixel-aspect-ratio=1/1", width, height, fps);
    GstCaps *c_vid = gst_caps_from_string(caps_s);
    g_object_set(vcaps, "caps", c_vid, NULL);
    gst_caps_unref(c_vid);
    g_free(caps_s);

    GstCaps *c_i420 = gst_caps_from_string("video/x-raw,format=I420");
    g_object_set(vcaps_i420, "caps", c_i420, NULL);
    gst_caps_unref(c_i420);

    g_object_set(q_prev, "leaky", 2, "max-size-buffers", 2, NULL);
    g_object_set(q_enc, "leaky", 2, "max-size-buffers", 4, NULL);
    g_object_set(q_vmux, "leaky", 2, "max-size-buffers", 8, NULL);

    if (is_x264) {
        g_object_set(venc,
                     "tune", 4, /* zerolatency */
                     "speed-preset", 1, /* ultrafast */
                     "bitrate", bitrate,
                     "key-int-max", fps,
                     NULL);
    } else {
        g_object_set(venc, "bitrate", bitrate * 1000, NULL);
    }
    g_object_set(vparse, "config-interval", -1, NULL);
    g_object_set(mux, "alignment", 7, NULL); /* 7 * 188 = 1316 B < 1500 MTU */
    g_object_set(udpsink, "host", host, "port", target_udp_port, "sync", FALSE, "async", FALSE, NULL);
    if (has_gtksink) {
        g_object_set(vsink_prev, "sync", FALSE, "async", FALSE, "force-aspect-ratio", TRUE, NULL);
    }

    gst_bin_add_many(GST_BIN(app->pipeline),
                     vsrc, vconv_in, vscale, vrate, vcaps, vbal, vtee,
                     q_prev, vconv_prev, vsink_prev,
                     q_enc, vconv_enc, vcaps_i420, venc, vparse, q_vmux,
                     mux, udpsink, NULL);
    if (vcrop) {
        gst_bin_add(GST_BIN(app->pipeline), vcrop);
    }

    gboolean ok_in = vcrop
        ? gst_element_link_many(vsrc, vconv_in, vcrop, vscale, vrate, vcaps, vbal, vtee, NULL)
        : gst_element_link_many(vsrc, vconv_in, vscale, vrate, vcaps, vbal, vtee, NULL);

    gboolean ok = ok_in &&
                  gst_element_link_many(vtee, q_prev, vconv_prev, vsink_prev, NULL) &&
                  gst_element_link_many(vtee, q_enc, vconv_enc, vcaps_i420, venc, vparse, q_vmux, mux, NULL) &&
                  gst_element_link(mux, udpsink);

    if (!ok) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Falha ao conectar pipeline de video.");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        gst_object_unref(app->pipeline);
        app->pipeline = NULL;
        return;
    }

    /* Ramo de Audio com tratamento DSP de voz (48kHz mono + filtro passa-faixa + compressor) */
    app->vol_elem = NULL;
    gboolean audio_active = FALSE;
    gboolean a_fallback = FALSE;
    gboolean dsp_active = FALSE;
    if (has_audio) {
        GstElement *asrc = edu_create_audio_source(asrc_mode, &a_fallback);
        GstElement *aconv1 = gst_element_factory_make("audioconvert", "aconv1");
        GstElement *aresamp = gst_element_factory_make("audioresample", "aresamp");
        GstElement *acaps = gst_element_factory_make("capsfilter", "acaps");
        GstElement *bandpass = (asrc_mode == 0) ? gst_element_factory_make("audiochebband", "bandpass") : NULL;
        GstElement *comp = (asrc_mode == 0) ? gst_element_factory_make("audiodynamic", "comp") : NULL;
        GstElement *aconv2 = gst_element_factory_make("audioconvert", "aconv2");
        GstElement *vol = gst_element_factory_make("volume", "vol");
        GstElement *q_aenc = gst_element_factory_make("queue", "q_aenc");
        GstElement *aenc = NULL, *aparse = NULL;
        GstElement *q_amux = gst_element_factory_make("queue", "q_amux");

        if (asrc && aconv1 && aresamp && acaps && aconv2 && vol && q_aenc && q_amux &&
            edu_create_audio_encoder_pair(&aenc, &aparse)) {
            /* 48kHz mono F32LE: taxa nativa do PipeWire/WASAPI + ideal para filtro DSP de voz */
            GstCaps *c_aud = gst_caps_from_string("audio/x-raw,format=F32LE,rate=48000,channels=1");
            g_object_set(acaps, "caps", c_aud, NULL);
            gst_caps_unref(c_aud);

            /* Sem leaky no audio para evitar picotes e estalos! */
            g_object_set(q_aenc, "max-size-time", (guint64)500 * GST_MSECOND, "max-size-buffers", 0, "max-size-bytes", 0, NULL);
            g_object_set(q_amux, "max-size-time", (guint64)500 * GST_MSECOND, "max-size-buffers", 0, "max-size-bytes", 0, NULL);

            double init_gain = gtk_range_get_value(GTK_RANGE(app->scale_mic_gain)) / 100.0;
            g_object_set(vol, "volume", init_gain, "mute", FALSE, NULL);

            gst_bin_add_many(GST_BIN(app->pipeline), asrc, aconv1, aresamp, acaps, aconv2, vol, q_aenc, aenc, aparse, q_amux, NULL);

            gboolean a_linked = FALSE;
            if (bandpass && comp) {
                /* Passa-faixa 120Hz-7.5kHz elimina ronco de ventoinha/chiado + compressor estabiliza voz */
                g_object_set(bandpass, "mode", 0, "lower-frequency", 120.0f, "upper-frequency", 7500.0f, "poles", 4, NULL);
                g_object_set(comp, "mode", 0, "threshold", 0.25f, "ratio", 0.4f, NULL);
                gst_bin_add_many(GST_BIN(app->pipeline), bandpass, comp, NULL);
                a_linked = gst_element_link_many(asrc, aconv1, aresamp, acaps, bandpass, comp, vol, aconv2, q_aenc, aenc, aparse, q_amux, mux, NULL);
                dsp_active = a_linked;
            } else {
                if (bandpass) gst_object_unref(bandpass);
                if (comp) gst_object_unref(comp);
                a_linked = gst_element_link_many(asrc, aconv1, aresamp, acaps, vol, aconv2, q_aenc, aenc, aparse, q_amux, mux, NULL);
            }

            if (a_linked) {
                app->vol_elem = vol;
                audio_active = TRUE;
            }
        } else {
            if (bandpass) gst_object_unref(bandpass);
            if (comp) gst_object_unref(comp);
        }
    }

    app->vbal_elem = vbal;

    /* Embute o widget de preview na tela */
    if (has_gtksink) {
        GtkWidget *w = NULL;
        g_object_get(vsink_prev, "widget", &w, NULL);
        if (w) {
            app->preview_widget = w;
            gtk_widget_set_hexpand(w, TRUE);
            gtk_widget_set_vexpand(w, TRUE);
            gtk_widget_hide(app->placeholder_box);
            gtk_box_pack_start(GTK_BOX(app->video_stage), w, TRUE, TRUE, 0);
            gtk_widget_show(w);
        }
    }

    GstBus *bus = gst_element_get_bus(app->pipeline);
    app->bus_watch_id = gst_bus_add_watch(bus, bus_watch_cb, app);
    gst_object_unref(bus);

    GstStateChangeReturn ret = gst_element_set_state(app->pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        gtk_label_set_text(GTK_LABEL(app->lbl_status), "Nao foi possivel iniciar a pipeline (PLAYING).");
        edu_set_status_class(app->lbl_status, "edu-status-err");
        stop_class(NULL, app);
        return;
    }

    app->streaming = TRUE;
    app->started_at = time(NULL);
    app->timer_id = g_timeout_add(1000, update_timer_cb, app);

    set_form_sensitive(app, FALSE);
    gtk_label_set_text(GTK_LABEL(app->lbl_badge), "AO VIVO");
    edu_set_badge_class(app->lbl_badge, "edu-badge-live");

    gchar *pinfo = g_strdup_printf("H.264 %dx%d @ %dfps (%d kbps) + %s -> MPEG-TS/UDP %s:%d%s",
                                   width, height, fps, bitrate,
                                   audio_active ? (dsp_active ? "Voz 48kHz (Filtro Ruido+Comp)" : "Audio 48kHz") : "Sem Audio",
                                   host, target_udp_port,
                                   v_fallback ? " [Webcam indisponivel: teste]" : "");
    gtk_label_set_text(GTK_LABEL(app->lbl_pipeline_info), pinfo);
    g_free(pinfo);

    gchar *st = g_strdup_printf("Transmitindo aula \"%s\" para %s:%d (%s).",
                                title, host, target_udp_port,
                                mode == 0 ? "via Servico EduStream" : "UDP Direto");
    gtk_label_set_text(GTK_LABEL(app->lbl_status), st);
    edu_set_status_class(app->lbl_status, "edu-status-ok");
    g_free(st);
}

static void toggle_theme(GtkButton *btn, gpointer user_data) {
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    app->dark_mode = !app->dark_mode;
    edu_apply_theme(app->dark_mode);
    gtk_button_set_label(btn, app->dark_mode ? "Tema Claro" : "Tema Escuro");
}

static void on_mode_changed(GtkComboBox *combo, gpointer user_data) {
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    gboolean via_server = (gtk_combo_box_get_active(combo) == 0);
    gtk_widget_set_sensitive(app->spin_signal_port, via_server);
}

static void on_destroy(GtkWidget *w, gpointer user_data) {
    (void)w;
    EduProfessorApp *app = (EduProfessorApp *)user_data;
    stop_class(NULL, app);
    gtk_main_quit();
}

static void add_form_row(GtkWidget *grid, int row, const char *label_txt, GtkWidget *field) {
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

    EduProfessorApp app;
    memset(&app, 0, sizeof(app));
    app.dark_mode = FALSE;
    edu_apply_theme(app.dark_mode);

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "EduStream — Transmissor (Professor)");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 1080, 660);
    gtk_window_set_position(GTK_WINDOW(app.window), GTK_WIN_POS_CENTER);
    g_signal_connect(app.window, "destroy", G_CALLBACK(on_destroy), &app);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app.window), root);

    /* ---- HEADER ---- */
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    edu_add_class(header, "edu-header");
    gtk_box_pack_start(GTK_BOX(root), header, FALSE, FALSE, 0);

    GtkWidget *tbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *lt = gtk_label_new("EduStream — Estudio do Professor");
    gtk_label_set_xalign(GTK_LABEL(lt), 0.0f);
    edu_add_class(lt, "edu-title");
    GtkWidget *ls = gtk_label_new("Transmissor de Aula Ao Vivo (Webcam + Microfone -> Pipeline GStreamer)");
    gtk_label_set_xalign(GTK_LABEL(ls), 0.0f);
    edu_add_class(ls, "edu-subtitle");
    gtk_box_pack_start(GTK_BOX(tbox), lt, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tbox), ls, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(header), tbox, TRUE, TRUE, 0);

    gchar *ips = edu_get_local_ips();
    gchar *ip_s = g_strdup_printf("IP Professor: %s", ips);
    GtkWidget *lip = gtk_label_new(ip_s);
    edu_add_class(lip, "edu-ip-pill");
    gtk_widget_set_valign(lip, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(header), lip, FALSE, FALSE, 0);
    g_free(ips);
    g_free(ip_s);

    app.lbl_timer = gtk_label_new("00:00:00");
    edu_add_class(app.lbl_timer, "edu-ip-pill");
    gtk_widget_set_valign(app.lbl_timer, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(header), app.lbl_timer, FALSE, FALSE, 0);

    app.lbl_badge = gtk_label_new("OFFLINE");
    edu_add_class(app.lbl_badge, "edu-badge-off");
    gtk_widget_set_valign(app.lbl_badge, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(header), app.lbl_badge, FALSE, FALSE, 0);

    app.btn_theme = gtk_button_new_with_label("Tema Escuro");
    edu_add_class(app.btn_theme, "edu-btn-header");
    gtk_widget_set_valign(app.btn_theme, GTK_ALIGN_CENTER);
    g_signal_connect(app.btn_theme, "clicked", G_CALLBACK(toggle_theme), &app);
    gtk_box_pack_start(GTK_BOX(header), app.btn_theme, FALSE, FALSE, 0);

    /* ---- CORPO RESPONSIVO (PANED IDENTICO AO ALUNO: 700px ESQUERDA + 350px DIREITA) ---- */
    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_container_set_border_width(GTK_CONTAINER(paned), 12);
    gtk_paned_set_position(GTK_PANED(paned), 700);
    gtk_box_pack_start(GTK_BOX(root), paned, TRUE, TRUE, 0);

    /* ESQUERDA: Palco de Preview 16:9 + Controles ao vivo */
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
    GtkWidget *ph1 = gtk_label_new("Pre-visualizacao da Aula Ao Vivo (16:9)");
    edu_add_class(ph1, "edu-video-placeholder-title");
    GtkWidget *ph2 = gtk_label_new("Preencha os dados ao lado e clique em \"Iniciar Aula\".");
    edu_add_class(ph2, "edu-video-placeholder-sub");
    gtk_box_pack_start(GTK_BOX(app.placeholder_box), ph1, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app.placeholder_box), ph2, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(app.video_stage), app.placeholder_box, TRUE, TRUE, 0);

    /* Barra de controles ao vivo sob o video */
    GtkWidget *live_bar = edu_create_card(NULL, NULL);
    GtkWidget *live_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(live_bar), live_row, FALSE, FALSE, 0);

    app.btn_mute_mic = gtk_button_new_with_label("Mutar Mic");
    gtk_widget_set_sensitive(app.btn_mute_mic, FALSE);
    g_signal_connect(app.btn_mute_mic, "clicked", G_CALLBACK(toggle_mic_cb), &app);

    GtkWidget *l_gain = gtk_label_new("Mic:");
    edu_add_class(l_gain, "edu-field-label");
    app.scale_mic_gain = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 200, 10);
    gtk_range_set_value(GTK_RANGE(app.scale_mic_gain), 100);
    gtk_scale_set_draw_value(GTK_SCALE(app.scale_mic_gain), FALSE);
    gtk_widget_set_size_request(app.scale_mic_gain, 95, -1);
    g_signal_connect(app.scale_mic_gain, "value-changed", G_CALLBACK(on_mic_gain_changed), &app);

    app.btn_toggle_cam = gtk_button_new_with_label("Pausar Camera");
    gtk_widget_set_sensitive(app.btn_toggle_cam, FALSE);
    g_signal_connect(app.btn_toggle_cam, "clicked", G_CALLBACK(toggle_cam_cb), &app);

    app.lbl_pipeline_info = gtk_label_new("Pipeline parada.");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_pipeline_info), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(app.lbl_pipeline_info), PANGO_ELLIPSIZE_END);
    edu_add_class(app.lbl_pipeline_info, "edu-muted");

    gtk_box_pack_start(GTK_BOX(live_row), app.btn_mute_mic, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(live_row), l_gain, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(live_row), app.scale_mic_gain, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(live_row), app.btn_toggle_cam, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(live_row), app.lbl_pipeline_info, TRUE, TRUE, 6);
    gtk_box_pack_start(GTK_BOX(left_col), live_bar, FALSE, FALSE, 0);

    app.lbl_status = gtk_label_new("Pronto para iniciar a transmissao.");
    gtk_label_set_xalign(GTK_LABEL(app.lbl_status), 0.0f);
    edu_add_class(app.lbl_status, "edu-status-muted");
    gtk_box_pack_start(GTK_BOX(left_col), app.lbl_status, FALSE, FALSE, 0);

    /* DIREITA: Coluna com scroll nas configuracoes + botoes fixos no rodape (100% responsivo!) */
    GtkWidget *right_outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_size_request(right_outer, 340, -1);
    gtk_widget_set_margin_start(right_outer, 6);
    gtk_paned_pack2(GTK_PANED(paned), right_outer, FALSE, FALSE);

    GtkWidget *sw_right = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw_right), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_box_pack_start(GTK_BOX(right_outer), sw_right, TRUE, TRUE, 0);

    GtkWidget *right_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(sw_right), right_col);

    /* Card 1: Dados da Aula (campos vazios com placeholder!) */
    GtkWidget *c_aula = edu_create_card("1. Identificacao da Aula", NULL);
    GtkWidget *g1 = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g1), 7);
    gtk_grid_set_column_spacing(GTK_GRID(g1), 10);
    app.entry_title = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.entry_title), "Ex: Aula 01 — Streaming Multimidia");
    app.entry_teacher = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.entry_teacher), "Digite o nome do professor");
    add_form_row(g1, 0, "Titulo:", app.entry_title);
    add_form_row(g1, 1, "Professor:", app.entry_teacher);
    gtk_box_pack_start(GTK_BOX(c_aula), g1, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right_col), c_aula, FALSE, FALSE, 0);

    /* Card 2: Conexao e Sinalizacao */
    GtkWidget *c_net = edu_create_card("2. Servico de Streaming / Rede", NULL);
    GtkWidget *g2 = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g2), 7);
    gtk_grid_set_column_spacing(GTK_GRID(g2), 10);
    app.combo_mode = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_mode), "Via Servico EduStream (Recomendado)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_mode), "Envio Direto UDP (P2P / VLC)");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_mode), 0);
    g_signal_connect(app.combo_mode, "changed", G_CALLBACK(on_mode_changed), &app);

    app.entry_host = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(app.entry_host), EDU_DEFAULT_HOST);

    app.spin_signal_port = gtk_spin_button_new_with_range(1024, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_signal_port), EDU_DEFAULT_SIGNAL_PORT);

    app.spin_udp_port = gtk_spin_button_new_with_range(1024, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_udp_port), EDU_DEFAULT_INGEST_PORT);

    add_form_row(g2, 0, "Modo:", app.combo_mode);
    add_form_row(g2, 1, "IP Destino:", app.entry_host);
    add_form_row(g2, 2, "Porta TCP:", app.spin_signal_port);
    add_form_row(g2, 3, "Porta UDP:", app.spin_udp_port);
    gtk_box_pack_start(GTK_BOX(c_net), g2, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right_col), c_net, FALSE, FALSE, 0);

    /* Card 3: Captura & Qualidade */
    GtkWidget *c_cap = edu_create_card("3. Captura e Qualidade", NULL);
    GtkWidget *g3 = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g3), 7);
    gtk_grid_set_column_spacing(GTK_GRID(g3), 10);

    app.combo_vsrc = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_vsrc), "Webcam Real (Camera)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_vsrc), "Video Teste (Bola em Movimento)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_vsrc), "Video Teste (Barras SMPTE)");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_vsrc), 0);

    app.combo_asrc = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_asrc), "Microfone Real");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_asrc), "Audio Teste (Tom 440 Hz)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_asrc), "Sem Audio (Apenas Video)");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_asrc), 0);

    app.combo_res = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_res), "640 x 360 (Fluido / Wi-Fi)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_res), "854 x 480 (SD 480p)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_res), "1280 x 720 (HD 720p)");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_res), 0);

    app.combo_fps = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_fps), "15 FPS");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_fps), "25 FPS (Padrao)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_fps), "30 FPS");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_fps), 1);

    app.combo_bitrate = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_bitrate), "500 kbps (Economico)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_bitrate), "800 kbps (Equilibrado)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_bitrate), "1500 kbps (Alta Qualidade)");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.combo_bitrate), "2500 kbps (HD)");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_bitrate), 1);

    add_form_row(g3, 0, "Video:", app.combo_vsrc);
    add_form_row(g3, 1, "Audio:", app.combo_asrc);
    add_form_row(g3, 2, "Resolucao:", app.combo_res);
    add_form_row(g3, 3, "Taxa:", app.combo_fps);
    add_form_row(g3, 4, "Bitrate:", app.combo_bitrate);
    gtk_box_pack_start(GTK_BOX(c_cap), g3, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(right_col), c_cap, FALSE, FALSE, 0);

    /* Botoes de acao SEMPRE visiveis no rodape da barra lateral */
    GtkWidget *btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    app.btn_start = gtk_button_new_with_label("Iniciar Aula");
    edu_add_class(app.btn_start, "edu-btn-success");
    g_signal_connect(app.btn_start, "clicked", G_CALLBACK(start_class), &app);

    app.btn_stop = gtk_button_new_with_label("Encerrar Aula");
    edu_add_class(app.btn_stop, "edu-btn-danger");
    gtk_widget_set_sensitive(app.btn_stop, FALSE);
    g_signal_connect(app.btn_stop, "clicked", G_CALLBACK(stop_class), &app);

    gtk_box_pack_start(GTK_BOX(btn_box), app.btn_start, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(btn_box), app.btn_stop, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(right_outer), btn_box, FALSE, FALSE, 2);

    /* Argumentos CLI opcionais para testes rapidos */
    gboolean autostart = FALSE;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--autostart") == 0 || strcmp(argv[i], "-a") == 0) {
            autostart = TRUE;
        } else if (strcmp(argv[i], "--test-src") == 0) {
            gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_vsrc), 1);
            gtk_combo_box_set_active(GTK_COMBO_BOX(app.combo_asrc), 1);
        } else if (strncmp(argv[i], "--ip=", 5) == 0) {
            gtk_entry_set_text(GTK_ENTRY(app.entry_host), argv[i] + 5);
        }
    }

    gtk_widget_show_all(app.window);
    if (autostart) {
        start_class(NULL, &app);
    }

    gtk_main();
    edu_net_cleanup();
    return 0;
}
