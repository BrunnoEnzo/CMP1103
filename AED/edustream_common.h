#ifndef EDUSTREAM_COMMON_H
#define EDUSTREAM_COMMON_H

#include <gtk/gtk.h>
#include <gst/gst.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <iphlpapi.h>
  typedef SOCKET edu_socket_t;
  #define EDU_INVALID_SOCKET INVALID_SOCKET
  #define edu_close_socket(s) closesocket(s)
  #define edu_socklen_t int
#else
  #include <unistd.h>
  #include <errno.h>
  #include <sys/types.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <ifaddrs.h>
  #include <net/if.h>
  typedef int edu_socket_t;
  #define EDU_INVALID_SOCKET (-1)
  #define edu_close_socket(s) close(s)
  #define edu_socklen_t socklen_t
#endif

#define EDU_DEFAULT_SIGNAL_PORT 5050
#define EDU_DEFAULT_INGEST_PORT 5000
#define EDU_DEFAULT_CLIENT_PORT 5002
#define EDU_DEFAULT_HOST        "127.0.0.1"

/* ============================================================================
 * REDE MULTIPLATAFORMA (LINUX / WINDOWS)
 * ============================================================================ */

static inline void edu_net_init(void) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
}

static inline void edu_net_cleanup(void) {
#ifdef _WIN32
    WSACleanup();
#endif
}

static inline void edu_set_socket_timeout(edu_socket_t sock, int ms) {
#ifdef _WIN32
    DWORD tv = (DWORD)ms;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

/* Descobre os enderecos IPv4 locais ativos (funciona em Linux e Windows) */
static inline gchar *edu_get_local_ips(void) {
    GString *str = g_string_new("");
#ifdef _WIN32
    ULONG outBufLen = 15000;
    PIP_ADAPTER_ADDRESSES pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(outBufLen);
    if (pAddresses) {
        if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                 NULL, pAddresses, &outBufLen) == ERROR_BUFFER_OVERFLOW) {
            free(pAddresses);
            pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(outBufLen);
        }
        if (pAddresses &&
            GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                 NULL, pAddresses, &outBufLen) == NO_ERROR) {
            for (PIP_ADAPTER_ADDRESSES curr = pAddresses; curr != NULL; curr = curr->Next) {
                if (curr->OperStatus != IfOperStatusUp) continue;
                if (curr->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                for (PIP_ADAPTER_UNICAST_ADDRESS ua = curr->FirstUnicastAddress; ua != NULL; ua = ua->Next) {
                    if (ua->Address.lpSockaddr && ua->Address.lpSockaddr->sa_family == AF_INET) {
                        struct sockaddr_in *sa = (struct sockaddr_in *)ua->Address.lpSockaddr;
                        char ip[INET_ADDRSTRLEN];
                        inet_ntop(AF_INET, &(sa->sin_addr), ip, INET_ADDRSTRLEN);
                        if (strncmp(ip, "169.254.", 8) == 0) continue;
                        if (str->len > 0) g_string_append(str, "  |  ");
                        g_string_append(str, ip);
                    }
                }
            }
        }
        if (pAddresses) free(pAddresses);
    }
#else
    struct ifaddrs *ifap = NULL, *ifa = NULL;
    if (getifaddrs(&ifap) == 0) {
        for (ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET) {
                if (ifa->ifa_flags & IFF_LOOPBACK) continue;
                if (!(ifa->ifa_flags & IFF_UP)) continue;
                if (strncmp(ifa->ifa_name, "docker", 6) == 0 ||
                    strncmp(ifa->ifa_name, "br-", 3) == 0 ||
                    strncmp(ifa->ifa_name, "veth", 4) == 0)
                    continue;
                struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
                char ip[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &(sa->sin_addr), ip, INET_ADDRSTRLEN);
                if (str->len > 0) g_string_append(str, "  |  ");
                g_string_append_printf(str, "%s (%s)", ip, ifa->ifa_name);
            }
        }
        freeifaddrs(ifap);
    }
#endif
    if (str->len == 0) g_string_assign(str, "127.0.0.1 (local)");
    return g_string_free(str, FALSE);
}

/* Requisicao TCP curta de sinalizacao (timeout 1.5s para nao travar a UI) */
static inline gboolean edu_tcp_request(const char *host, int port, const char *req, char *resp, size_t resp_size) {
    if (resp && resp_size > 0) resp[0] = '\0';

    edu_socket_t sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == EDU_INVALID_SOCKET) return FALSE;

    edu_set_socket_timeout(sock, 1500);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) <= 0) {
        edu_close_socket(sock);
        return FALSE;
    }

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        edu_close_socket(sock);
        return FALSE;
    }

    size_t len = strlen(req);
    if (send(sock, req, (int)len, 0) <= 0) {
        edu_close_socket(sock);
        return FALSE;
    }

    if (resp && resp_size > 1) {
        int n = recv(sock, resp, (int)(resp_size - 1), 0);
        if (n > 0) {
            resp[n] = '\0';
            char *nl = strpbrk(resp, "\r\n");
            if (nl) *nl = '\0';
        } else {
            edu_close_socket(sock);
            return FALSE;
        }
    }

    edu_close_socket(sock);
    return TRUE;
}

/* ============================================================================
 * FABRICAS GSTREAMER MULTIPLATAFORMA (WINDOWS + LINUX)
 * ============================================================================ */

static inline GstElement *edu_try_element_list(const char **candidates, const char *name) {
    for (int i = 0; candidates[i] != NULL; i++) {
        GstElement *el = gst_element_factory_make(candidates[i], name);
        if (el) {
            if (gst_element_set_state(el, GST_STATE_READY) == GST_STATE_CHANGE_SUCCESS) {
                gst_element_set_state(el, GST_STATE_NULL);
                return el;
            }
            gst_object_unref(el);
        }
    }
    return NULL;
}

/* mode: 0 = Webcam Real, 1 = Video de Teste (Bola), 2 = Barras SMPTE */
static inline GstElement *edu_create_video_source(int mode, gboolean *used_fallback) {
    if (used_fallback) *used_fallback = FALSE;
    if (mode == 0) {
#ifdef _WIN32
        const char *cams[] = {"mfvideosrc", "ksvideosrc", "autovideosrc", NULL};
#else
        const char *cams[] = {"v4l2src", "pipewiresrc", "autovideosrc", NULL};
#endif
        GstElement *cam = edu_try_element_list(cams, "vsrc");
        if (cam) return cam;
        if (used_fallback) *used_fallback = TRUE;
    }
    GstElement *src = gst_element_factory_make("videotestsrc", "vsrc");
    if (src) {
        g_object_set(src, "is-live", TRUE, "pattern", (mode == 2) ? 0 : 18, NULL); /* 18=ball, 0=smpte */
    }
    return src;
}

/* mode: 0 = Microfone Real, 1 = Tom de Teste 440Hz, 2 = Sem Audio (retorna NULL) */
static inline GstElement *edu_create_audio_source(int mode, gboolean *used_fallback) {
    if (used_fallback) *used_fallback = FALSE;
    if (mode == 2) return NULL;
    if (mode == 0) {
#ifdef _WIN32
        const char *mics[] = {"wasapi2src", "wasapisrc", "directsoundsrc", "autoaudiosrc", NULL};
#else
        const char *mics[] = {"pulsesrc", "pipewiresrc", "alsasrc", "autoaudiosrc", NULL};
#endif
        GstElement *mic = edu_try_element_list(mics, "asrc");
        if (mic) {
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(mic), "buffer-time")) {
                g_object_set(mic, "buffer-time", (gint64)40000, "latency-time", (gint64)10000, NULL);
            }
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(mic), "do-timestamp")) {
                g_object_set(mic, "do-timestamp", TRUE, NULL);
            }
            return mic;
        }
        if (used_fallback) *used_fallback = TRUE;
    }
    GstElement *src = gst_element_factory_make("audiotestsrc", "asrc");
    if (src) {
        g_object_set(src, "is-live", TRUE, "wave", 0, "freq", 440.0, "volume", 0.15, NULL);
    }
    return src;
}

static inline GstElement *edu_create_audio_sink(void) {
#ifdef _WIN32
    const char *sinks[] = {"wasapi2sink", "wasapisink", "directsoundsink", "autoaudiosink", NULL};
#else
    const char *sinks[] = {"pulsesink", "alsasink", "autoaudiosink", NULL};
#endif
    GstElement *sink = edu_try_element_list(sinks, "asink");
    if (!sink) {
        sink = gst_element_factory_make("autoaudiosink", "asink");
    }
    if (sink && g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "buffer-time")) {
        g_object_set(sink, "buffer-time", (gint64)100000, "latency-time", (gint64)20000, NULL);
    }
    return sink;
}

/* Cria codificador de audio (AAC ou MP3 fallback) + respectivo parser */
static inline gboolean edu_create_audio_encoder_pair(GstElement **enc_out, GstElement **parse_out) {
    *enc_out = NULL;
    *parse_out = NULL;

    GstElement *enc = gst_element_factory_make("avenc_aac", "aenc");
    if (enc) {
        GstElement *parse = gst_element_factory_make("aacparse", "aparse");
        if (parse) {
            g_object_set(enc, "bitrate", 128000, NULL);
            *enc_out = enc;
            *parse_out = parse;
            return TRUE;
        }
        gst_object_unref(enc);
    }

    enc = gst_element_factory_make("voaacenc", "aenc");
    if (enc) {
        GstElement *parse = gst_element_factory_make("aacparse", "aparse");
        if (parse) {
            g_object_set(enc, "bitrate", 128000, NULL);
            *enc_out = enc;
            *parse_out = parse;
            return TRUE;
        }
        gst_object_unref(enc);
    }

    enc = gst_element_factory_make("lamemp3enc", "aenc");
    if (enc) {
        GstElement *parse = gst_element_factory_make("mpegaudioparse", "aparse");
        if (parse) {
            g_object_set(enc, "bitrate", 128, "cbr", TRUE, NULL);
            *enc_out = enc;
            *parse_out = parse;
            return TRUE;
        }
        gst_object_unref(enc);
    }
    return FALSE;
}

/* ============================================================================
 * SISTEMA DE DESIGN EDUSTREAM (CSS IMUNE A TEMA ESCURO FORCADO DO SISTEMA!)
 * ============================================================================ */

static const char *EDU_CSS_LIGHT =
    "window, .background { background-color: #F1F5F9; background-image: none; color: #0F172A; font-family: 'Segoe UI', 'Ubuntu', 'Cantarell', sans-serif; }\n"
    "scrolledwindow, viewport { background-color: transparent; background-image: none; border: none; }\n"
    "paned > separator { background-color: #CBD5E1; min-width: 5px; min-height: 5px; }\n"
    "label { color: #0F172A; }\n"
    ".edu-header { background-color: #0F172A; background-image: none; padding: 12px 18px; border-bottom: 3px solid #2563EB; }\n"
    ".edu-header label { color: #F8FAFC; }\n"
    ".edu-title { font-size: 17px; font-weight: 800; color: #FFFFFF; }\n"
    ".edu-subtitle { font-size: 11px; color: #94A3B8; }\n"
    ".edu-ip-pill { background-color: #1E293B; color: #93C5FD; border: 1px solid #334155; border-radius: 14px; padding: 4px 12px; font-size: 11px; font-weight: 600; }\n"
    ".edu-card { background-color: #FFFFFF; background-image: none; border: 1px solid #CBD5E1; border-radius: 10px; padding: 12px 14px; }\n"
    ".edu-card-title { font-size: 12.5px; font-weight: 700; color: #1E3A8A; margin-bottom: 4px; }\n"
    ".edu-field-label { font-size: 11.5px; font-weight: 600; color: #334155; }\n"
    ".edu-muted { font-size: 11px; color: #475569; }\n"
    ".edu-metric-card { background-color: #FFFFFF; background-image: none; border: 1px solid #CBD5E1; border-top: 3px solid #2563EB; border-radius: 10px; padding: 10px 14px; }\n"
    ".edu-metric-label { font-size: 10.5px; font-weight: 700; color: #64748B; }\n"
    ".edu-metric-value { font-size: 19px; font-weight: 800; color: #0F172A; }\n"
    ".edu-video-stage { background-color: #0B1120; background-image: none; border-radius: 10px; border: 1px solid #334155; }\n"
    ".edu-video-stage label { color: #E2E8F0; }\n"
    ".edu-video-placeholder-title { font-size: 16px; font-weight: 700; color: #F8FAFC; }\n"
    ".edu-video-placeholder-sub { font-size: 12px; color: #94A3B8; }\n"
    ".edu-banner-live { background-color: #EFF6FF; background-image: none; border: 1px solid #93C5FD; border-left: 5px solid #2563EB; border-radius: 8px; padding: 8px 14px; }\n"
    ".edu-banner-live label { color: #0F172A; }\n"
    ".edu-badge-live { background-color: #DC2626; background-image: none; color: #FFFFFF; border-radius: 12px; padding: 3px 10px; font-size: 11px; font-weight: 800; }\n"
    ".edu-badge-ok { background-color: #16A34A; background-image: none; color: #FFFFFF; border-radius: 12px; padding: 3px 10px; font-size: 11px; font-weight: 800; }\n"
    ".edu-badge-off { background-color: #475569; background-image: none; color: #F8FAFC; border-radius: 12px; padding: 3px 10px; font-size: 11px; font-weight: 700; }\n"
    ".edu-status-ok { color: #15803D; font-weight: 700; }\n"
    ".edu-status-err { color: #B91C1C; font-weight: 700; }\n"
    ".edu-status-info { color: #1D4ED8; font-weight: 700; }\n"
    ".edu-status-muted { color: #475569; font-weight: 600; }\n"
    "entry, spinbutton, spinbutton entry { background-color: #FFFFFF; background-image: none; color: #0F172A; border: 1px solid #94A3B8; border-radius: 6px; padding: 5px 8px; caret-color: #0F172A; }\n"
    "entry:focus, spinbutton:focus { border-color: #2563EB; }\n"
    "spinbutton button { background-color: #E2E8F0; background-image: none; color: #0F172A; border: 1px solid #CBD5E1; }\n"
    "combobox button, combobox button.combo { background-color: #FFFFFF; background-image: none; color: #0F172A; border: 1px solid #94A3B8; border-radius: 6px; padding: 5px 10px; }\n"
    "combobox button label { color: #0F172A; }\n"
    "menu, menuitem { background-color: #FFFFFF; background-image: none; color: #0F172A; }\n"
    "menuitem:hover { background-color: #DBEAFE; color: #0F172A; }\n"
    "button { background-color: #E2E8F0; background-image: none; color: #0F172A; border: 1px solid #CBD5E1; border-radius: 7px; padding: 6px 12px; font-weight: 600; }\n"
    "button label { color: #0F172A; }\n"
    "button:hover { background-color: #CBD5E1; }\n"
    "button:disabled { opacity: 0.5; }\n"
    "button.edu-btn-primary { background-color: #2563EB; background-image: none; color: #FFFFFF; border: 1px solid #1D4ED8; }\n"
    "button.edu-btn-primary label { color: #FFFFFF; }\n"
    "button.edu-btn-primary:hover { background-color: #1D4ED8; }\n"
    "button.edu-btn-success { background-color: #16A34A; background-image: none; color: #FFFFFF; border: 1px solid #15803D; }\n"
    "button.edu-btn-success label { color: #FFFFFF; }\n"
    "button.edu-btn-success:hover { background-color: #15803D; }\n"
    "button.edu-btn-danger { background-color: #DC2626; background-image: none; color: #FFFFFF; border: 1px solid #B91C1C; }\n"
    "button.edu-btn-danger label { color: #FFFFFF; }\n"
    "button.edu-btn-danger:hover { background-color: #B91C1C; }\n"
    "button.edu-btn-header { background-color: #1E293B; background-image: none; color: #F8FAFC; border: 1px solid #475569; padding: 4px 10px; font-size: 11px; }\n"
    "button.edu-btn-header label { color: #F8FAFC; }\n"
    "button.edu-btn-header:hover { background-color: #334155; }\n"
    "textview, textview text { background-color: #F8FAFC; background-image: none; color: #0F172A; font-family: 'Consolas', 'Ubuntu Mono', monospace; font-size: 11px; }\n"
    "treeview.view { background-color: #FFFFFF; background-image: none; color: #0F172A; }\n"
    "treeview.view:selected { background-color: #DBEAFE; color: #0F172A; }\n"
    "treeview header button { background-color: #E2E8F0; background-image: none; color: #0F172A; font-weight: 700; border: 1px solid #CBD5E1; }\n"
    "treeview header button label { color: #0F172A; }\n"
    "scale trough { background-color: #CBD5E1; min-height: 6px; border-radius: 3px; }\n"
    "scale highlight { background-color: #2563EB; border-radius: 3px; }\n"
    "scale slider { background-color: #FFFFFF; border: 2px solid #2563EB; min-width: 14px; min-height: 14px; border-radius: 8px; }\n"
    "separator { background-color: #CBD5E1; }\n";

static const char *EDU_CSS_DARK =
    "window, .background { background-color: #0B1120; background-image: none; color: #F1F5F9; font-family: 'Segoe UI', 'Ubuntu', 'Cantarell', sans-serif; }\n"
    "scrolledwindow, viewport { background-color: transparent; background-image: none; border: none; }\n"
    "paned > separator { background-color: #334155; min-width: 5px; min-height: 5px; }\n"
    "label { color: #F1F5F9; }\n"
    ".edu-header { background-color: #020617; background-image: none; padding: 12px 18px; border-bottom: 3px solid #3B82F6; }\n"
    ".edu-header label { color: #F8FAFC; }\n"
    ".edu-title { font-size: 17px; font-weight: 800; color: #FFFFFF; }\n"
    ".edu-subtitle { font-size: 11px; color: #94A3B8; }\n"
    ".edu-ip-pill { background-color: #1E293B; color: #93C5FD; border: 1px solid #334155; border-radius: 14px; padding: 4px 12px; font-size: 11px; font-weight: 600; }\n"
    ".edu-card { background-color: #1E293B; background-image: none; border: 1px solid #334155; border-radius: 10px; padding: 12px 14px; }\n"
    ".edu-card-title { font-size: 12.5px; font-weight: 700; color: #60A5FA; margin-bottom: 4px; }\n"
    ".edu-field-label { font-size: 11.5px; font-weight: 600; color: #CBD5E1; }\n"
    ".edu-muted { font-size: 11px; color: #94A3B8; }\n"
    ".edu-metric-card { background-color: #1E293B; background-image: none; border: 1px solid #334155; border-top: 3px solid #3B82F6; border-radius: 10px; padding: 10px 14px; }\n"
    ".edu-metric-label { font-size: 10.5px; font-weight: 700; color: #94A3B8; }\n"
    ".edu-metric-value { font-size: 19px; font-weight: 800; color: #F8FAFC; }\n"
    ".edu-video-stage { background-color: #020617; background-image: none; border-radius: 10px; border: 1px solid #334155; }\n"
    ".edu-video-stage label { color: #E2E8F0; }\n"
    ".edu-video-placeholder-title { font-size: 16px; font-weight: 700; color: #F8FAFC; }\n"
    ".edu-video-placeholder-sub { font-size: 12px; color: #94A3B8; }\n"
    ".edu-banner-live { background-color: #172554; background-image: none; border: 1px solid #1D4ED8; border-left: 5px solid #3B82F6; border-radius: 8px; padding: 8px 14px; }\n"
    ".edu-banner-live label { color: #F8FAFC; }\n"
    ".edu-badge-live { background-color: #DC2626; background-image: none; color: #FFFFFF; border-radius: 12px; padding: 3px 10px; font-size: 11px; font-weight: 800; }\n"
    ".edu-badge-ok { background-color: #16A34A; background-image: none; color: #FFFFFF; border-radius: 12px; padding: 3px 10px; font-size: 11px; font-weight: 800; }\n"
    ".edu-badge-off { background-color: #475569; background-image: none; color: #F8FAFC; border-radius: 12px; padding: 3px 10px; font-size: 11px; font-weight: 700; }\n"
    ".edu-status-ok { color: #4ADE80; font-weight: 700; }\n"
    ".edu-status-err { color: #F87171; font-weight: 700; }\n"
    ".edu-status-info { color: #60A5FA; font-weight: 700; }\n"
    ".edu-status-muted { color: #94A3B8; font-weight: 600; }\n"
    "entry, spinbutton, spinbutton entry { background-color: #0F172A; background-image: none; color: #F8FAFC; border: 1px solid #475569; border-radius: 6px; padding: 5px 8px; caret-color: #F8FAFC; }\n"
    "entry:focus, spinbutton:focus { border-color: #3B82F6; }\n"
    "spinbutton button { background-color: #334155; background-image: none; color: #F8FAFC; border: 1px solid #475569; }\n"
    "combobox button, combobox button.combo { background-color: #0F172A; background-image: none; color: #F8FAFC; border: 1px solid #475569; border-radius: 6px; padding: 5px 10px; }\n"
    "combobox button label { color: #F8FAFC; }\n"
    "menu, menuitem { background-color: #1E293B; background-image: none; color: #F8FAFC; }\n"
    "menuitem:hover { background-color: #334155; color: #FFFFFF; }\n"
    "button { background-color: #334155; background-image: none; color: #F8FAFC; border: 1px solid #475569; border-radius: 7px; padding: 6px 12px; font-weight: 600; }\n"
    "button label { color: #F8FAFC; }\n"
    "button:hover { background-color: #475569; }\n"
    "button:disabled { opacity: 0.45; }\n"
    "button.edu-btn-primary { background-color: #2563EB; background-image: none; color: #FFFFFF; border: 1px solid #3B82F6; }\n"
    "button.edu-btn-primary label { color: #FFFFFF; }\n"
    "button.edu-btn-primary:hover { background-color: #3B82F6; }\n"
    "button.edu-btn-success { background-color: #16A34A; background-image: none; color: #FFFFFF; border: 1px solid #22C55E; }\n"
    "button.edu-btn-success label { color: #FFFFFF; }\n"
    "button.edu-btn-success:hover { background-color: #22C55E; }\n"
    "button.edu-btn-danger { background-color: #DC2626; background-image: none; color: #FFFFFF; border: 1px solid #EF4444; }\n"
    "button.edu-btn-danger label { color: #FFFFFF; }\n"
    "button.edu-btn-danger:hover { background-color: #EF4444; }\n"
    "button.edu-btn-header { background-color: #1E293B; background-image: none; color: #F8FAFC; border: 1px solid #475569; padding: 4px 10px; font-size: 11px; }\n"
    "button.edu-btn-header label { color: #F8FAFC; }\n"
    "button.edu-btn-header:hover { background-color: #334155; }\n"
    "textview, textview text { background-color: #0F172A; background-image: none; color: #E2E8F0; font-family: 'Consolas', 'Ubuntu Mono', monospace; font-size: 11px; }\n"
    "treeview.view { background-color: #0F172A; background-image: none; color: #F1F5F9; }\n"
    "treeview.view:selected { background-color: #1D4ED8; color: #FFFFFF; }\n"
    "treeview header button { background-color: #334155; background-image: none; color: #F8FAFC; font-weight: 700; border: 1px solid #475569; }\n"
    "treeview header button label { color: #F8FAFC; }\n"
    "scale trough { background-color: #334155; min-height: 6px; border-radius: 3px; }\n"
    "scale highlight { background-color: #3B82F6; border-radius: 3px; }\n"
    "scale slider { background-color: #F8FAFC; border: 2px solid #3B82F6; min-width: 14px; min-height: 14px; border-radius: 8px; }\n"
    "separator { background-color: #334155; }\n";

static GtkCssProvider *g_edu_css_provider = NULL;

static inline void edu_apply_theme(gboolean dark_mode) {
    GtkSettings *settings = gtk_settings_get_default();
    if (settings) {
        g_object_set(settings, "gtk-application-prefer-dark-theme", dark_mode, NULL);
    }
    GdkScreen *screen = gdk_screen_get_default();
    if (!screen) return;

    if (!g_edu_css_provider) {
        g_edu_css_provider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_screen(
            screen,
            GTK_STYLE_PROVIDER(g_edu_css_provider),
            GTK_STYLE_PROVIDER_PRIORITY_USER
        );
    }
    const char *css = dark_mode ? EDU_CSS_DARK : EDU_CSS_LIGHT;
    gtk_css_provider_load_from_data(g_edu_css_provider, css, -1, NULL);
}

static inline void edu_add_class(GtkWidget *w, const char *cls) {
    gtk_style_context_add_class(gtk_widget_get_style_context(w), cls);
}

static inline void edu_set_status_class(GtkWidget *w, const char *cls) {
    GtkStyleContext *ctx = gtk_widget_get_style_context(w);
    gtk_style_context_remove_class(ctx, "edu-status-ok");
    gtk_style_context_remove_class(ctx, "edu-status-err");
    gtk_style_context_remove_class(ctx, "edu-status-info");
    gtk_style_context_remove_class(ctx, "edu-status-muted");
    gtk_style_context_add_class(ctx, cls);
}

static inline void edu_set_badge_class(GtkWidget *w, const char *cls) {
    GtkStyleContext *ctx = gtk_widget_get_style_context(w);
    gtk_style_context_remove_class(ctx, "edu-badge-live");
    gtk_style_context_remove_class(ctx, "edu-badge-ok");
    gtk_style_context_remove_class(ctx, "edu-badge-off");
    gtk_style_context_add_class(ctx, cls);
}

static inline GtkWidget *edu_create_card(const char *title, GtkWidget **content_box_out) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    edu_add_class(card, "edu-card");
    if (title && title[0] != '\0') {
        GtkWidget *lbl = gtk_label_new(title);
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        edu_add_class(lbl, "edu-card-title");
        gtk_box_pack_start(GTK_BOX(card), lbl, FALSE, FALSE, 0);
    }
    if (content_box_out) *content_box_out = card;
    return card;
}

#endif /* EDUSTREAM_COMMON_H */
