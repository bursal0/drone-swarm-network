/* web.c — the viewer in a web browser:  viewer --from ADDR --web tcp:127.0.0.1:8080
 *
 * The viewer reads frames as always (shm:, file:, or the center's fifo:/tcp: WATCH) and is ALSO a
 * small web server. A browser that opens http://127.0.0.1:8080/ gets one page (web_page.h); the
 * page then opens /events and receives every new frame as one line of JSON (Server-Sent Events)
 * and draws it on a <canvas>.
 *
 * HTTP is just text lines over TCP: "GET /events HTTP/1.1", some header lines, an empty line. So
 * the server is built on the same channel API as everything else (chan_listen, chan_accept,
 * chan_recv of lines, chan_send): no socket code here.
 *
 *   /                 the page
 *   /events           a stream: "data: {frame}" for every new frame (text/event-stream)
 *   /api/frame        the newest frame, as JSON           (a read-only query API)
 *   /api/drone/ID     one drone: id, zone, slot, x, y, color, state
 *   /api/info         where the frames come from, and the center we steer (or null)
 *   /api/status       the center's STATUS, as JSON
 *   POST /api/cmd?c=pause|resume|stop|tempo|kill&arg=N
 *                     one operator command to the center, exactly as swarmctl sends it
 *
 * Steering: the web viewer is also an operator. For each command it opens its own OPERATE
 * connection to the center (like swarmctl), sends one line and reads one answer. The center does
 * not know or care that a browser is behind it.
 * A command must be a POST with the header "X-Swarm: 1". A browser sends such a header from
 * another site only after asking our permission first (a CORS "preflight"), which this server
 * never gives: so a web page elsewhere cannot stop your show behind your back.
 *
 * Threads: a reader thread keeps the newest frame in a mailbox (newest wins, as in gui.c); main
 * accepts browsers; each browser connection gets a thread of its own. web_lock guards the
 * mailbox and is the only lock.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "util.h"
#include "viewer.h"
#include "web_page.h"

#define PING_MS 5000            /* an idle event stream says ": ping" this often (and so finds
                                   out when its browser has gone) */

static pthread_mutex_t web_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  web_new = PTHREAD_COND_INITIALIZER;
static Frame           newest;          /* the mailbox: the newest frame ...           */
static unsigned long   newest_seq;      /* ... how many frames so far (0: none yet) ... */
static int             source_ended;    /* ... and whether the source has ended         */
static const char     *source_addr;     /* SETUP: --from                                 */
static const char     *center_addr;     /* SETUP: the center we steer, or NULL           */

/* ----------------------------------------------------------------------------- the frames */

/* A live source (the center's fifo:/tcp: address, or an shm: bus) may come back: the next show
 * on the same address. A file: recording does not. */
static int can_come_back(const char *addr)
{
    return strncmp(addr, "file:", 5) != 0;
}

static void *reader(void *arg)
{
    Viewer *v = arg;
    static Frame f;
    for (;;) {
        int r = viewer_next(v, &f, 500);
        if (r == -2 || r == 0) {
            continue;                           /* nothing yet, or a torn frame: skip it */
        }
        pthread_mutex_lock(&web_lock);
        if (r < 0) {
            source_ended = 1;
        } else {
            newest = f;
            newest_seq++;
            source_ended = 0;
        }
        pthread_cond_broadcast(&web_new);       /* every browser's thread looks */
        int done = r < 0 || f.finished;
        pthread_mutex_unlock(&web_lock);
        if (!done) {
            continue;
        }
        /* This show is over: the last frame stays in the mailbox. Wait for the next show on the
         * same address (a new center), so the page goes on without being reloaded. */
        if (!can_come_back(source_addr)) {
            return NULL;
        }
        chan_close(v->chan);
        v->chan = NULL;
        while (viewer_open(v, source_addr) != 0) {
            sleep(1);
        }
    }
}

/* The frame as one line of JSON. Drones are a flat list, 4 numbers each: x, y, color, state. */
static int frame_json(const Frame *f, char *out, size_t cap)
{
    int len = snprintf(out, cap,
                       "{\"beat\":%d,\"last\":%d,\"w\":%u,\"h\":%u,\"nc\":%u,\"nf\":%u,\"tempo\":%u,"
                       "\"paused\":%u,\"finished\":%u,\"collisions\":%u,\"speed\":%u,\"d\":[",
                       f->beat, f->last_beat, f->w, f->h, f->n_captains, f->n_followers,
                       f->tempo_bpm, f->paused, f->finished, f->collisions, f->speed_violations);
    int n = f->n_captains * f->n_followers;
    for (int i = 0; i < n && i < MAX_DRONES && (size_t)len < cap; i++) {
        const DroneView *d = &f->drones[i];
        len += snprintf(out + len, cap - len, "%s%u,%u,%u,%u", i ? "," : "", d->x, d->y, d->color,
                        d->state);
    }
    if ((size_t)len < cap) {
        len += snprintf(out + len, cap - len, "]}");
    }
    return (size_t)len < cap ? len : (int)cap - 1;
}

/* ------------------------------------------------------------------------------- HTTP */

/* One HTTP answer: the status line, the headers, an empty line, then the body. */
static void respond(chan_t *c, const char *status, const char *type, const char *body)
{
    size_t blen = strlen(body), cap = blen + 256;
    char *msg = malloc(cap);
    if (msg == NULL) {
        return;
    }
    int len = snprintf(msg, cap,
                       "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                       "Cache-Control: no-store\r\nConnection: close\r\n\r\n%s",
                       status, type, blen, body);
    chan_send(c, msg, (size_t)len);
    free(msg);
}

/* /events: the newest frame now, then each new one, until the browser leaves. */
static void event_stream(chan_t *c)
{
    const char *head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                       "Cache-Control: no-store\r\nConnection: keep-alive\r\n\r\n";
    if (chan_send(c, head, strlen(head)) != 0) {
        return;
    }
    static __thread char json[64 + MAX_DRONES * 16];
    static __thread char event[64 + MAX_DRONES * 16 + 16];
    static __thread Frame f;
    unsigned long seen = 0;
    for (;;) {
        pthread_mutex_lock(&web_lock);
        struct timespec until = deadline_in(PING_MS);
        while (newest_seq == seen) {
            if (pthread_cond_timedwait(&web_new, &web_lock, &until) != 0) {
                break;
            }
        }
        int got = newest_seq != seen;
        if (got) {
            f = newest;                         /* copy out; format and send without the lock */
            seen = newest_seq;
        }
        pthread_mutex_unlock(&web_lock);

        int ok;
        if (got) {
            frame_json(&f, json, sizeof(json));
            int len = snprintf(event, sizeof(event), "data: %s\n\n", json);   /* one event */
            ok = chan_send(c, event, (size_t)len) == 0;
        } else {
            ok = chan_send(c, ": ping\n\n", 8) == 0;    /* a comment line: keeps it alive */
        }
        if (!ok) {
            return;                             /* the browser has gone */
        }
    }
}

/* /api/drone/ID */
static void drone_query(chan_t *c, const char *id_text)
{
    char *end;
    long id = strtol(id_text, &end, 10);
    pthread_mutex_lock(&web_lock);
    Frame f = newest;
    unsigned long have = newest_seq;
    pthread_mutex_unlock(&web_lock);
    int n = f.n_captains * f.n_followers;
    if (have == 0 || end == id_text || *end != '\0' || id < 0 || id >= n || id >= MAX_DRONES) {
        respond(c, "404 Not Found", "application/json", "{\"error\":\"no such drone\"}\n");
        return;
    }
    static const char *states[] = {"none", "ok", "lost"};
    const DroneView *d = &f.drones[id];
    char body[256];
    snprintf(body, sizeof(body),
             "{\"id\":%ld,\"zone\":%ld,\"slot\":%ld,\"x\":%u,\"y\":%u,\"color\":%u,\"state\":\"%s\","
             "\"beat\":%d}\n",
             id, id / f.n_followers, id % f.n_followers, d->x, d->y, d->color,
             states[d->state <= 2 ? d->state : 0], f.beat);
    respond(c, "200 OK", "application/json", body);
}

/* One operator command to the center: the answer line into out. 0, or -1 (no center). */
static int operate(const char *cmd, char *out, size_t cap)
{
    if (center_addr == NULL) {
        snprintf(out, cap, "ERR no center to steer (start the viewer with --center ADDR)");
        return -1;
    }
    chan_t *c = chan_open(center_addr, CHAN_BOTH);
    if (c == NULL) {
        snprintf(out, cap, "ERR the center at %s cannot be reached", center_addr);
        return -1;
    }
    ssize_t r = -1;
    if (chan_send(c, "OPERATE", 7) == 0 && chan_send(c, cmd, strlen(cmd)) == 0) {
        r = chan_recv(c, out, cap, 3000);
    }
    chan_close(c);
    if (r < 0) {
        snprintf(out, cap, "ERR no answer from the center");
        return -1;
    }
    return 0;
}

/* text as a JSON string (with its quotes) into out */
static void json_string(const char *text, char *out, size_t cap)
{
    size_t o = 0;
    out[o++] = '"';
    for (const char *p = text; *p != '\0' && o + 3 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            out[o++] = '\\';
        }
        out[o++] = (unsigned char)*p < 32 ? ' ' : *p;
    }
    out[o++] = '"';
    out[o] = '\0';
}

/* The value of NAME in a query string "a=1&b=2", or "" */
static void query_value(const char *query, const char *name, char *out, size_t cap)
{
    out[0] = '\0';
    size_t n = strlen(name);
    for (const char *p = query; p != NULL && *p != '\0'; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (strncmp(p, name, n) == 0 && p[n] == '=') {
            size_t len = strcspn(p + n + 1, "&");
            if (len >= cap) len = cap - 1;
            memcpy(out, p + n + 1, len);
            out[len] = '\0';
            return;
        }
    }
}

/* POST /api/cmd: only the operator's own words, checked here before the center sees them. */
static void command(chan_t *c, const char *query, int trusted)
{
    char word[16], arg[16], cmd[48], answer[MAX_LINE], quoted[2 * MAX_LINE], body[3 * MAX_LINE];
    if (!trusted) {
        respond(c, "403 Forbidden", "application/json", "{\"error\":\"commands need POST and X-Swarm: 1\"}\n");
        return;
    }
    query_value(query, "c", word, sizeof(word));
    query_value(query, "arg", arg, sizeof(arg));
    char *end;
    long n = strtol(arg, &end, 10);
    int has_arg = arg[0] != '\0' && *end == '\0';
    if ((strcmp(word, "pause") == 0 || strcmp(word, "resume") == 0 || strcmp(word, "stop") == 0) && !arg[0]) {
        snprintf(cmd, sizeof(cmd), "%s", word);
    } else if ((strcmp(word, "tempo") == 0 || strcmp(word, "kill") == 0) && has_arg) {
        snprintf(cmd, sizeof(cmd), "%s %ld", word, n);
    } else {
        respond(c, "400 Bad Request", "application/json", "{\"error\":\"unknown command\"}\n");
        return;
    }
    int rc = operate(cmd, answer, sizeof(answer));
    json_string(answer, quoted, sizeof(quoted));
    snprintf(body, sizeof(body), "{\"ok\":%s,\"answer\":%s}\n",
             rc == 0 && strncmp(answer, "OK", 2) == 0 ? "true" : "false", quoted);
    respond(c, "200 OK", "application/json", body);
}

/* GET /api/status: STATUS, as JSON ("OK beat=3 last_beat=55 captains=4 ..." -> {"beat":3,...}) */
static void status(chan_t *c)
{
    char answer[MAX_LINE], body[3 * MAX_LINE], quoted[2 * MAX_LINE];
    int beat, last, caps, standby, paused, tempo;
    if (operate("STATUS", answer, sizeof(answer)) == 0 &&
        sscanf(answer, "OK beat=%d last_beat=%d captains=%d standby=%d paused=%d tempo=%d",
               &beat, &last, &caps, &standby, &paused, &tempo) == 6) {
        snprintf(body, sizeof(body),
                 "{\"ok\":true,\"beat\":%d,\"last\":%d,\"captains\":%d,\"standby\":%d,"
                 "\"paused\":%d,\"tempo\":%d}\n", beat, last, caps, standby, paused, tempo);
    } else {
        json_string(answer, quoted, sizeof(quoted));
        snprintf(body, sizeof(body), "{\"ok\":false,\"answer\":%s}\n", quoted);
    }
    respond(c, "200 OK", "application/json", body);
}

/* GET /api/info */
static void info(chan_t *c)
{
    char src[300], ctr[300], body[700];
    json_string(source_addr, src, sizeof(src));
    if (center_addr != NULL) {
        json_string(center_addr, ctr, sizeof(ctr));
    } else {
        snprintf(ctr, sizeof(ctr), "null");
    }
    snprintf(body, sizeof(body), "{\"source\":%s,\"center\":%s}\n", src, ctr);
    respond(c, "200 OK", "application/json", body);
}

/* One browser connection: read the request, answer it. */
static void *client(void *arg)
{
    chan_t *c = arg;
    char line[MAX_LINE], method[8] = "", path[200] = "";
    ssize_t r = chan_recv(c, line, sizeof(line), 3000);
    if (r >= 0) {
        sscanf(line, "%7s %199s", method, path);          /* "GET /events HTTP/1.1" */
    }
    /* The header lines, up to the empty one. Long ones (cookies) are CHAN_TOOBIG: skipped. */
    int trusted = 0;                                     /* "X-Swarm: 1" was among them */
    while (r != CHAN_CLOSED && r != CHAN_TIMEOUT) {
        r = chan_recv(c, line, sizeof(line), 3000);
        if (r >= 0 && (line[0] == '\0' || strcmp(line, "\r") == 0)) {
            break;
        }
        if (r >= 0 && strncasecmp(line, "X-Swarm: 1", 10) == 0) {
            trusted = 1;
        }
    }
    char *query = strchr(path, '?');
    if (query != NULL) {
        *query++ = '\0';                                 /* "/events?x=1" -> "/events" */
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/cmd") == 0) {
        command(c, query, trusted);
    } else if (strcmp(method, "GET") != 0) {
        respond(c, "405 Method Not Allowed", "text/plain", "only GET, and POST /api/cmd\n");
    } else if (strcmp(path, "/api/status") == 0) {
        status(c);
    } else if (strcmp(path, "/api/info") == 0) {
        info(c);
    } else if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        respond(c, "200 OK", "text/html; charset=utf-8", WEB_PAGE);
    } else if (strcmp(path, "/events") == 0) {
        event_stream(c);
    } else if (strcmp(path, "/api/frame") == 0) {
        static __thread char json[64 + MAX_DRONES * 16];
        pthread_mutex_lock(&web_lock);
        Frame f = newest;
        unsigned long have = newest_seq;
        pthread_mutex_unlock(&web_lock);
        if (have == 0) {
            respond(c, "404 Not Found", "application/json", "{\"error\":\"no frame yet\"}\n");
        } else {
            int len = frame_json(&f, json, sizeof(json) - 2);
            json[len] = '\n';
            json[len + 1] = '\0';
            respond(c, "200 OK", "application/json", json);
        }
    } else if (strncmp(path, "/api/drone/", 11) == 0) {
        drone_query(c, path + 11);
    } else {
        respond(c, "404 Not Found", "text/plain", "not found\n");
    }
    chan_close(c);
    return NULL;
}

int viewer_web(Viewer *v, const char *source, const char *center, const char *http_addr)
{
    source_addr = source;
    center_addr = center;
    chan_t *server = chan_listen(http_addr);
    if (server == NULL) {
        fprintf(stderr, "viewer: cannot listen on %s\n", http_addr);
        return 2;
    }
    char host[64] = "";
    int port = chan_addr(server, CHAN_LOCAL, host, sizeof(host));
    fprintf(stderr, "viewer: open http://%s:%d/ in a browser (Ctrl-C to stop)\n",
            strcmp(host, "0.0.0.0") == 0 ? "127.0.0.1" : host, port);

    pthread_t tid;
    pthread_create(&tid, NULL, reader, v);
    pthread_detach(tid);
    for (;;) {                                  /* serve until Ctrl-C: the last frame stays */
        chan_t *c = chan_accept(server, 1000);
        if (c == NULL) {
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, client, c) != 0) {
            chan_close(c);
            continue;
        }
        pthread_detach(t);
    }
}
