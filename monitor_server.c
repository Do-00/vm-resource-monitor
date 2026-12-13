/*
 * monitor_server.c — VM Resource Monitoring Server (과제 3단계)
 *
 * 하는 일
 *   1) 여러 VM의 모니터링 프로세스(vm_monitor)로부터 동시에 메시지를 받는다.
 *        poll() 하나로 여러 연결을 처리한다 (fork·공유메모리 없이 단일 프로세스).
 *   2) 받은 데이터를 파일로 저장한다.
 *        data/metrics.csv         : 모든 사용량 보고 (METRIC)
 *        data/scale_requests.csv  : 모든 확장 요청 (SCALE_REQ)
 *        data/server.log          : 연결·해제·오류 등 서버 이벤트
 *   3) VM별 모니터링 상태와 확장 요청 내역을 관리하고 상태 정보를 제공한다.
 *        주기적으로 상태표를 화면에 출력하고 data/status.txt 에도 기록한다.
 *        상태: ONLINE(정상 수신) / STALE(연결은 있으나 수신 지연) / OFFLINE(연결 끊김)
 *
 * 받는 메시지 형식 (한 줄 = 메시지 하나)
 *   TYPE=METRIC|VM=..|CPU=..|MEM=..|DISK=..|TIME=..
 *   TYPE=SCALE_REQ|VM=..|RES=CPU|MEM|DISK|USAGE=..|THRESHOLD=..|TIME=..
 *
 * 빌드 : gcc -Wall -Wextra -O2 -o monitor_server monitor_server.c
 * 실행 : ./monitor_server <포트> [상태 출력 주기(초), 기본 10]
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_CONNS        32
#define MAX_VMS          32
#define LINE_MAX_LEN     512
#define BUF_SIZE         (LINE_MAX_LEN * 4)
#define STALE_SEC        15     /* 이 시간 동안 수신이 없으면 STALE */
#define DEFAULT_STATUS   10
#define DATA_DIR         "data"

/* 클라이언트 VM 이 전원 차단·망 단절로 FIN 없이 사라지면 서버는 알아챌 방법이 없다.
 * TCP keepalive 로 마지막 수신 후 KA_IDLE 초부터 KA_INTVL 초 간격으로 KA_CNT 번 확인해
 * 응답이 없으면 커널이 연결을 끊는다 (최대 10 + 5 x 3 = 25초) */
#define KA_IDLE          10
#define KA_INTVL         5
#define KA_CNT           3

enum { RES_CPU, RES_MEM, RES_DISK, RES_COUNT };
static const char *RES_NAME[RES_COUNT] = { "CPU", "MEM", "DISK" };

/* VM별 상태 */
typedef struct {
    char   id[64];
    char   ip[INET_ADDRSTRLEN];
    int    conns;                 /* 현재 열린 연결 수 (0이면 OFFLINE) */
    double cpu, mem, disk;        /* 마지막 사용률 */
    time_t last_seen;             /* 마지막 수신 시각 (서버 기준) */
    long   metric_count;          /* 받은 사용량 보고 수 */
    long   scale_count[RES_COUNT];/* 리소스별 확장 요청 수 */
    char   last_scale[96];        /* 최근 확장 요청 요약 */
} VmState;

/* 연결별 상태 */
typedef struct {
    int    fd;
    char   ip[INET_ADDRSTRLEN];
    char   buf[BUF_SIZE];         /* TCP 는 메시지 경계가 없어서 '\n' 이 올 때까지 모아둔다 */
    size_t len;
    int    vm;                    /* 이 연결이 보고하는 VM 인덱스 (첫 메시지 전에는 -1) */
} Conn;

static VmState g_vms[MAX_VMS];
static int     g_vm_count = 0;
static Conn    g_conns[MAX_CONNS];
static long    g_bad_lines = 0;   /* 형식이 잘못된 메시지 수 */

static FILE *g_metrics, *g_scale, *g_log;

static volatile sig_atomic_t g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }

/* ---------------------------------------------------------------
 * 유틸리티
 * --------------------------------------------------------------- */
static void now_str(char *buf, size_t len, time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%S%z", &tm);
}

/* 서버 이벤트를 화면과 server.log 에 동시에 남긴다 */
static void log_event(const char *fmt, ...)
{
    char ts[40], msg[512];
    now_str(ts, sizeof(ts), time(NULL));

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    printf("[%s] %s\n", ts, msg);
    if (g_log) { fprintf(g_log, "%s %s\n", ts, msg); fflush(g_log); }
}

/* CSV 파일을 열고, 새 파일이면 헤더를 쓴다 */
static FILE *open_csv(const char *path, const char *header)
{
    FILE *fp = fopen(path, "a");
    if (!fp) { perror(path); exit(1); }
    fseek(fp, 0, SEEK_END);
    if (ftell(fp) == 0) { fprintf(fp, "%s\n", header); fflush(fp); }
    return fp;
}

/* VM 식별자로 상태를 찾고, 없으면 새로 등록 */
static int find_or_add_vm(const char *id, const char *ip)
{
    for (int i = 0; i < g_vm_count; i++)
        if (strcmp(g_vms[i].id, id) == 0) return i;

    if (g_vm_count >= MAX_VMS) return -1;
    VmState *v = &g_vms[g_vm_count];
    memset(v, 0, sizeof(*v));
    snprintf(v->id, sizeof(v->id), "%s", id);
    snprintf(v->ip, sizeof(v->ip), "%s", ip);
    strcpy(v->last_scale, "-");
    log_event("[NEW VM] %s (%s) 등록", id, ip);
    return g_vm_count++;
}

/* ---------------------------------------------------------------
 * 메시지 처리
 * --------------------------------------------------------------- */
typedef struct {
    const char *type, *vm, *time, *res;
    double cpu, mem, disk, usage, threshold;
    int has_cpu, has_mem, has_disk, has_usage, has_threshold;
} Msg;

/* 영숫자와 extra 에 든 문자만 허용하고, 길이는 1 이상 maxlen 미만인지 검사한다.
 * VM 이름에 쉼표가 들어오면 CSV 열이 깨지고, 너무 긴 이름은 잘려 저장되면서
 * 같은 VM 을 매번 새 VM 으로 등록하게 되므로 저장하기 전에 걸러낸다. */
static int valid_chars(const char *s, size_t maxlen, const char *extra)
{
    size_t n = strlen(s);
    if (n == 0 || n >= maxlen) return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && !strchr(extra, *s)) return 0;
    return 1;
}

/* 'KEY=VALUE|KEY=VALUE|...' 를 분해한다. line 은 내부에서 잘라 쓰므로 수정된다 */
static int parse_msg(char *line, Msg *m)
{
    memset(m, 0, sizeof(*m));
    char *save = NULL;
    for (char *tok = strtok_r(line, "|", &save); tok; tok = strtok_r(NULL, "|", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) return -1;
        *eq = '\0';
        const char *k = tok, *v = eq + 1;
        char *end;

        if      (!strcmp(k, "TYPE")) m->type = v;
        else if (!strcmp(k, "VM"))   m->vm   = v;
        else if (!strcmp(k, "TIME")) m->time = v;
        else if (!strcmp(k, "RES"))  m->res  = v;
        else {
            double d = strtod(v, &end);
            /* !(0 <= d <= 100) 로 써야 NaN 도 걸러진다 (NaN 은 어떤 비교도 거짓) */
            if (end == v || *end != '\0' || !(d >= 0.0 && d <= 100.0)) return -1;
            if      (!strcmp(k, "CPU"))       { m->cpu = d;       m->has_cpu = 1; }
            else if (!strcmp(k, "MEM"))       { m->mem = d;       m->has_mem = 1; }
            else if (!strcmp(k, "DISK"))      { m->disk = d;      m->has_disk = 1; }
            else if (!strcmp(k, "USAGE"))     { m->usage = d;     m->has_usage = 1; }
            else if (!strcmp(k, "THRESHOLD")) { m->threshold = d; m->has_threshold = 1; }
            else return -1;
        }
    }
    if (!m->type || !m->vm || !m->time || !*m->vm) return -1;
    if (!valid_chars(m->vm, sizeof(((VmState *)0)->id), "-_.")) return -1;  /* 호스트명에 쓰는 문자만 */
    if (!valid_chars(m->time, 40, "-:+")) return -1;                        /* 시각에 쓰는 문자만 */
    if (!strcmp(m->type, "METRIC"))
        return (m->has_cpu && m->has_mem && m->has_disk) ? 0 : -1;
    if (!strcmp(m->type, "SCALE_REQ"))
        return (m->res && m->has_usage && m->has_threshold) ? 0 : -1;
    return -1;
}

static int res_index(const char *name)
{
    for (int i = 0; i < RES_COUNT; i++)
        if (!strcmp(name, RES_NAME[i])) return i;
    return -1;
}

static void handle_line(Conn *c, char *line)
{
    if (*line == '\0') return;

    char original[LINE_MAX_LEN];
    snprintf(original, sizeof(original), "%s", line);

    Msg m;
    int ok = (parse_msg(line, &m) == 0);
    int r  = (ok && !strcmp(m.type, "SCALE_REQ")) ? res_index(m.res) : 0;
    if (!ok || r < 0) {
        g_bad_lines++;
        log_event("[BAD] %s: 잘못된 형식의 메시지 무시 → \"%.80s\"", c->ip, original);
        return;
    }

    int vi = find_or_add_vm(m.vm, c->ip);
    if (vi < 0) { log_event("[ERROR] VM 수 한도(%d) 초과: %s", MAX_VMS, m.vm); return; }
    VmState *v = &g_vms[vi];

    if (c->vm != vi) {            /* 이 연결이 처음 보고하는 VM */
        if (c->vm >= 0) g_vms[c->vm].conns--;
        /* 다른 IP 에서 같은 이름이 동시에 보고하면 VM 복제로 호스트명이 겹쳤거나 누군가 사칭한 것.
         * 경고만 남기고 메시지는 그대로 반영한다 (막으려면 인증이 필요).
         * 아래 IP 기록도 이 '처음 보고' 때만 하므로, 사칭 연결이 끊긴 뒤에도 IP 칸이 그 주소로 남는다 */
        if (v->conns > 0 && strcmp(v->ip, c->ip) != 0)
            log_event("[WARN] VM 식별자 중복 의심: '%s' 를 %s 와 %s 가 동시에 사용", m.vm, v->ip, c->ip);
        c->vm = vi;
        v->conns++;
        snprintf(v->ip, sizeof(v->ip), "%s", c->ip);
    }

    time_t now = time(NULL);
    char recv_ts[40];
    now_str(recv_ts, sizeof(recv_ts), now);
    v->last_seen = now;

    if (!strcmp(m.type, "METRIC")) {
        v->cpu = m.cpu; v->mem = m.mem; v->disk = m.disk;
        v->metric_count++;
        fprintf(g_metrics, "%s,%s,%s,%.2f,%.2f,%.2f,%s\n",
                recv_ts, c->ip, m.vm, m.cpu, m.mem, m.disk, m.time);
        fflush(g_metrics);
        printf("[RECV ] %-12s CPU %6.2f%% | MEM %6.2f%% | DISK %6.2f%%\n",
               m.vm, m.cpu, m.mem, m.disk);
    } else {
        v->scale_count[r]++;
        snprintf(v->last_scale, sizeof(v->last_scale), "%s %.2f%% @%s", m.res, m.usage, m.time);
        fprintf(g_scale, "%s,%s,%s,%s,%.2f,%.2f,%s\n",
                recv_ts, c->ip, m.vm, m.res, m.usage, m.threshold, m.time);
        fflush(g_scale);
        printf("[SCALE] %-12s %s %.2f%% > %.1f%% → 확장 요청 수신 (누적 %ld건)\n",
               m.vm, m.res, m.usage, m.threshold, v->scale_count[r]);
    }
}

/* 접속한 소켓에 keepalive 를 켠다 */
static void set_keepalive(int fd)
{
    int on = 1, idle = KA_IDLE, intvl = KA_INTVL, cnt = KA_CNT;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
}

/* 연결에서 읽은 바이트를 버퍼에 쌓고, 완성된 줄('\n')마다 처리한다 */
static int handle_read(Conn *c)
{
    ssize_t n = recv(c->fd, c->buf + c->len, sizeof(c->buf) - c->len - 1, 0);
    if (n == 0) { errno = 0; return -1; }   /* 상대가 연결을 정상 종료(FIN) */
    if (n < 0) return -1;                   /* 오류: keepalive 실패면 ETIMEDOUT */
    c->len += (size_t)n;
    c->buf[c->len] = '\0';

    char *start = c->buf, *nl;
    while ((nl = strchr(start, '\n')) != NULL) {
        *nl = '\0';
        if (nl > start && nl[-1] == '\r') nl[-1] = '\0';
        if (strlen(start) >= LINE_MAX_LEN) {
            g_bad_lines++;
            log_event("[BAD] %s: 너무 긴 메시지 무시", c->ip);
        } else {
            handle_line(c, start);
        }
        start = nl + 1;
    }

    /* 아직 '\n' 이 안 온 나머지는 버퍼 앞으로 옮겨둔다 */
    c->len = strlen(start);
    memmove(c->buf, start, c->len + 1);
    if (c->len >= sizeof(c->buf) - 1) {   /* 줄바꿈 없이 버퍼가 가득 참 → 버림 */
        g_bad_lines++;
        log_event("[BAD] %s: 줄바꿈 없는 과도한 데이터 버림", c->ip);
        c->len = 0;
    }
    return 0;
}

static void close_conn(Conn *c, const char *reason)
{
    const char *vm = (c->vm >= 0) ? g_vms[c->vm].id : "(미확인)";
    log_event("[DISCONNECT] %s (%s): %s", vm, c->ip, reason);
    if (c->vm >= 0 && g_vms[c->vm].conns > 0) g_vms[c->vm].conns--;
    close(c->fd);
    c->fd = -1;
}

/* ---------------------------------------------------------------
 * 상태 정보 제공
 * --------------------------------------------------------------- */
static const char *vm_status(const VmState *v, time_t now)
{
    if (v->conns <= 0) return "OFFLINE";
    if (now - v->last_seen > STALE_SEC) return "STALE";
    return "ONLINE";
}

static void render_status(FILE *out)
{
    time_t now = time(NULL);
    char ts[40];
    now_str(ts, sizeof(ts), now);

    fprintf(out, "==================== VM 모니터링 상태 (%s) ====================\n", ts);
    /* 표 머리글은 영어: 한글은 글자 폭이 달라 열이 어긋나기 때문 */
    fprintf(out, "%-12s %-16s %-8s %7s %7s %7s %7s %12s  %s\n",
            "VM", "IP", "STATUS", "CPU%", "MEM%", "DISK%", "REPORTS", "SCALE(C/M/D)", "LAST_SCALE_REQ");
    for (int i = 0; i < g_vm_count; i++) {
        const VmState *v = &g_vms[i];
        char req[32];
        snprintf(req, sizeof(req), "%ld/%ld/%ld",
                 v->scale_count[RES_CPU], v->scale_count[RES_MEM], v->scale_count[RES_DISK]);
        fprintf(out, "%-12s %-16s %-8s %7.2f %7.2f %7.2f %7ld %12s  %s\n",
                v->id, v->ip, vm_status(v, now), v->cpu, v->mem, v->disk,
                v->metric_count, req, v->last_scale);
    }
    if (g_vm_count == 0) fprintf(out, "(아직 보고한 VM 없음)\n");
    fprintf(out, "잘못된 메시지: %ld건 | 저장 위치: %s/\n", g_bad_lines, DATA_DIR);
    fprintf(out, "==========================================================================================\n");
}

/* 화면 출력 + status.txt 기록 (임시 파일에 쓴 뒤 교체해서 읽는 쪽이 반쯤 쓴 파일을 보지 않게 함) */
static void publish_status(void)
{
    render_status(stdout);
    FILE *fp = fopen(DATA_DIR "/status.txt.tmp", "w");
    if (!fp) return;
    render_status(fp);
    fclose(fp);
    rename(DATA_DIR "/status.txt.tmp", DATA_DIR "/status.txt");
}

/* ---------------------------------------------------------------
 * main
 * --------------------------------------------------------------- */
int main(int argc, char *argv[])
{
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "사용법: %s <포트> [상태 출력 주기(초), 기본 %d]\n", argv[0], DEFAULT_STATUS);
        return 1;
    }
    int port = atoi(argv[1]);
    int status_every = (argc == 3) ? atoi(argv[2]) : DEFAULT_STATUS;
    if (port < 1 || port > 65535 || status_every < 1) {
        fprintf(stderr, "포트(1~65535)와 주기(1 이상)를 확인하세요\n");
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (mkdir(DATA_DIR, 0755) < 0 && errno != EEXIST) { perror("mkdir " DATA_DIR); return 1; }
    g_metrics = open_csv(DATA_DIR "/metrics.csv",
                         "recv_time,client_ip,vm,cpu,mem,disk,sent_time");
    g_scale   = open_csv(DATA_DIR "/scale_requests.csv",
                         "recv_time,client_ip,vm,resource,usage,threshold,sent_time");
    g_log     = fopen(DATA_DIR "/server.log", "a");

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    int on = 1;
    /* 서버를 껐다 바로 켜도 "Address already in use" 없이 같은 포트를 다시 쓰게 함 */
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((unsigned short)port);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    if (listen(lfd, 16) < 0) { perror("listen"); return 1; }

    for (int i = 0; i < MAX_CONNS; i++) g_conns[i].fd = -1;
    log_event("== VM Resource Monitoring Server 시작: 포트 %d, 상태 출력 %d초마다", port, status_every);

    time_t next_status = time(NULL) + status_every;
    struct pollfd pfds[MAX_CONNS + 1];
    int idx[MAX_CONNS + 1];

    while (g_running) {
        /* 감시할 소켓 목록: [0] = 접속 대기 소켓, 나머지 = 열린 연결들 */
        int n = 0;
        pfds[n].fd = lfd; pfds[n].events = POLLIN; idx[n++] = -1;
        for (int i = 0; i < MAX_CONNS; i++)
            if (g_conns[i].fd >= 0) { pfds[n].fd = g_conns[i].fd; pfds[n].events = POLLIN; idx[n++] = i; }

        int ready = poll(pfds, (nfds_t)n, 1000);   /* 최대 1초 대기 → 상태 출력 시점 확인 */
        if (ready < 0 && errno != EINTR) { perror("poll"); break; }

        if (ready > 0) {
            /* 새 접속 */
            if (pfds[0].revents & POLLIN) {
                struct sockaddr_in ca;
                socklen_t cl = sizeof(ca);
                int cfd = accept(lfd, (struct sockaddr *)&ca, &cl);
                if (cfd >= 0) {
                    char ip[INET_ADDRSTRLEN];
                    inet_ntop(AF_INET, &ca.sin_addr, ip, sizeof(ip));
                    int slot = -1;
                    for (int i = 0; i < MAX_CONNS; i++) if (g_conns[i].fd < 0) { slot = i; break; }
                    if (slot < 0) {
                        log_event("[REJECT] %s: 연결 수 한도(%d) 초과", ip, MAX_CONNS);
                        close(cfd);
                    } else {
                        Conn *c = &g_conns[slot];
                        set_keepalive(cfd);
                        c->fd = cfd; c->len = 0; c->vm = -1;
                        snprintf(c->ip, sizeof(c->ip), "%s", ip);
                        log_event("[CONNECT] %s 접속", ip);
                    }
                }
            }
            /* 기존 연결의 데이터 */
            for (int k = 1; k < n; k++) {
                if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                Conn *c = &g_conns[idx[k]];
                if (handle_read(c) < 0) close_conn(c, errno ? strerror(errno) : "연결 종료");
            }
        }

        if (time(NULL) >= next_status) {
            publish_status();
            next_status = time(NULL) + status_every;
        }
    }

    log_event("== 서버 종료 요청 수신, 정리 중");
    for (int i = 0; i < MAX_CONNS; i++)
        if (g_conns[i].fd >= 0) close_conn(&g_conns[i], "서버 종료");
    publish_status();
    close(lfd);
    fclose(g_metrics); fclose(g_scale);
    if (g_log) fclose(g_log);
    return 0;
}
