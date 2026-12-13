/*
 * vm_monitor.c — VM Resource Monitoring Process (과제 1·2단계)
 *
 * 하는 일
 *   1) 주기적으로 CPU·메모리·디스크 사용률을 수집한다.
 *        CPU  : /proc/stat 을 두 시점에서 읽어 그 사이의 사용 비율 계산
 *        MEM  : /proc/meminfo 의 MemTotal, MemAvailable 기준
 *        DISK : statvfs("/") — df 명령과 같은 계산 방식
 *   2) 매 주기마다 사용량(METRIC) 메시지를 서버로 보낸다.
 *   3) 사용률이 임계치(기본 60%)를 넘은 리소스마다 확장 요청(SCALE_REQ) 메시지를 보낸다.
 *        메시지에는 VM 식별자, 리소스 종류, 사용률, 요청 시간이 들어간다.
 *   4) 서버가 꺼져 있거나 연결이 끊기면 다음 주기에 자동으로 다시 연결한다.
 *
 * 메시지 형식 (한 줄 = 메시지 하나, 줄 끝은 '\n')
 *   TYPE=METRIC|VM=mon-client1|CPU=12.34|MEM=20.10|DISK=26.50|TIME=2026-11-20T15:00:00+0000
 *   TYPE=SCALE_REQ|VM=mon-client1|RES=CPU|USAGE=97.12|THRESHOLD=60.00|TIME=2026-11-20T15:00:05+0000
 *
 * 빌드 : gcc -Wall -Wextra -O2 -o vm_monitor vm_monitor.c
 * 실행 : ./vm_monitor <서버IP> <포트> [주기(초), 기본 5] [임계치(%), 기본 60]
 *        VM 식별자는 이 VM의 호스트명(hostname)을 자동으로 사용한다.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_INTERVAL  5
#define DEFAULT_THRESHOLD 60.0
#define MSG_MAX           512
#define VM_ID_MAX         64

/* ---------------------------------------------------------------
 * 종료 처리: Ctrl+C(SIGINT) 또는 kill(SIGTERM)을 받으면 루프를 끝낸다
 * --------------------------------------------------------------- */
static volatile sig_atomic_t g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }

/* ---------------------------------------------------------------
 * 1단계: 리소스 수집
 * --------------------------------------------------------------- */
typedef struct {
    unsigned long long idle;   /* idle + iowait */
    unsigned long long total;  /* 모든 시간의 합 */
} CpuSample;

/* /proc/stat 첫 줄(cpu 전체 합계)을 읽는다 */
static int read_cpu(CpuSample *s)
{
    FILE *fp = fopen("/proc/stat", "r");
    if (!fp) return -1;

    unsigned long long v[8] = {0}; /* user nice system idle iowait irq softirq steal */
    int n = fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    fclose(fp);
    if (n < 4) return -1;

    s->idle  = v[3] + v[4];
    s->total = 0;
    for (int i = 0; i < 8; i++) s->total += v[i];
    return 0;
}

/* 이전 측정(prev) 이후 지금까지의 CPU 사용률. prev 는 현재 값으로 갱신된다 */
static double cpu_usage(CpuSample *prev)
{
    CpuSample cur;
    if (read_cpu(&cur) < 0) return -1.0;

    unsigned long long d_total = cur.total - prev->total;
    unsigned long long d_idle  = cur.idle  - prev->idle;
    *prev = cur;

    if (d_total == 0) return 0.0;
    return 100.0 * (double)(d_total - d_idle) / (double)d_total;
}

/* 메모리 사용률 = (전체 - 실제로 쓸 수 있는 양) / 전체 */
static double mem_usage(void)
{
    FILE *fp = fopen("/proc/meminfo", "r");
    if (!fp) return -1.0;

    char line[256];
    unsigned long total = 0, avail = 0;
    while (fgets(line, sizeof(line), fp)) {
        sscanf(line, "MemTotal: %lu kB", &total);
        sscanf(line, "MemAvailable: %lu kB", &avail);
        if (total && avail) break;
    }
    fclose(fp);

    if (total == 0) return -1.0;
    return 100.0 * (double)(total - avail) / (double)total;
}

/* 디스크 사용률 = 사용량 / (사용량 + 일반 사용자가 쓸 수 있는 여유) — df 와 같은 식 */
static double disk_usage(const char *path)
{
    struct statvfs st;
    if (statvfs(path, &st) < 0) return -1.0;

    double used  = (double)(st.f_blocks - st.f_bfree) * st.f_frsize;
    double avail = (double)st.f_bavail * st.f_frsize;
    if (used + avail <= 0) return 0.0;
    return 100.0 * used / (used + avail);
}

/* 현재 시각을 ISO 8601 형식 문자열로 (예: 2026-11-20T15:00:00+0000) */
static void now_iso8601(char *buf, size_t len)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%S%z", &tm);
}

/* ---------------------------------------------------------------
 * 2단계: 서버 연결과 메시지 전송
 * --------------------------------------------------------------- */
/* 서버 VM 이 꺼졌거나 네트워크가 끊겨 응답이 없을 때 connect/send 가 기다리는 최대 시간.
 * 없으면 connect 가 SYN 재전송으로 약 2분간 멈춰 그동안 수집도 멈춘다. */
#define NET_TIMEOUT_SEC 3

/* 서버 VM 이 FIN 없이 사라지면 send 는 커널 버퍼가 찰 때까지 계속 "성공"하고,
 * TCP 재전송 한도(기본 약 15분)가 지나야 오류가 난다. 보낸 데이터가 이 시간 동안
 * 확인(ACK)되지 않으면 커널이 연결을 끊게 해서 유실 구간을 줄인다. */
#define USER_TIMEOUT_MS 10000

static int connect_server(const char *ip, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    /* 리눅스에서는 SO_SNDTIMEO 가 send 뿐 아니라 connect 의 대기 시간에도 적용된다 */
    struct timeval tv = { .tv_sec = NET_TIMEOUT_SEC, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons((unsigned short)port);
    inet_pton(AF_INET, ip, &addr.sin_addr);   /* 형식은 main 에서 미리 검사함 */
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int e = errno;
        /* 시간 초과면 커널이 EINPROGRESS 를 돌려주므로 알아보기 쉬운 오류로 바꾼다 */
        if (e == EINPROGRESS || e == EAGAIN) e = ETIMEDOUT;
        close(fd);
        errno = e;   /* close 가 errno 를 바꾸지 않도록 원인을 되살린다 */
        return -1;
    }
    unsigned int ut = USER_TIMEOUT_MS;
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &ut, sizeof(ut));
    return fd;
}

/* 서버가 연결을 닫았는지 데이터를 읽어 가지 않고 확인한다.
 * 서버 프로세스가 끝나면 커널이 FIN 을 보내는데, 이를 모른 채 send 하면
 * 첫 메시지는 커널 버퍼에 들어가 "전송 성공"으로 처리되지만 실제로는 사라진다. */
static int peer_closed(int fd)
{
    char c;
    ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) { errno = 0; return 1; }                             /* 정상 종료(FIN) */
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return 1;  /* RST 등 오류 */
    return 0;                                                        /* 아직 연결됨 */
}

/* 한 줄 전체를 보낸다. 실패하면 연결을 닫고 *fd 를 -1로 만든다 (다음 주기에 재연결) */
static int send_line(int *fd, const char *msg)
{
    if (*fd < 0) return -1;

    size_t len = strlen(msg), off = 0;
    while (off < len) {
        /* MSG_NOSIGNAL: 끊긴 연결에 쓸 때 프로세스가 SIGPIPE 로 죽지 않게 함 */
        ssize_t n = send(*fd, msg + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(*fd);
            *fd = -1;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr, "사용법: %s <서버IP> <포트> [주기(초), 기본 %d] [임계치(%%), 기본 %.0f]\n",
            prog, DEFAULT_INTERVAL, DEFAULT_THRESHOLD);
    exit(1);
}

int main(int argc, char *argv[])
{
    if (argc < 3 || argc > 5) usage(argv[0]);

    const char *server_ip = argv[1];
    int    port      = atoi(argv[2]);
    int    interval  = (argc >= 4) ? atoi(argv[3]) : DEFAULT_INTERVAL;
    double threshold = (argc >= 5) ? atof(argv[4]) : DEFAULT_THRESHOLD;

    if (port < 1 || port > 65535 || interval < 1 || threshold <= 0 || threshold >= 100)
        usage(argv[0]);

    /* IP 형식이 틀리면 연결이 영원히 실패하므로 시작할 때 막는다 */
    struct in_addr ip_check;
    if (inet_pton(AF_INET, server_ip, &ip_check) != 1) {
        fprintf(stderr, "서버 IP 형식 오류: %s (IPv4 숫자 주소만 가능)\n", server_ip);
        return 1;
    }

    char vm_id[VM_ID_MAX];
    if (gethostname(vm_id, sizeof(vm_id)) < 0) {
        perror("gethostname");
        return 1;
    }
    vm_id[sizeof(vm_id) - 1] = '\0';

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    setvbuf(stdout, NULL, _IOLBF, 0); /* tee 로 파일에 남길 때도 줄 단위로 바로 기록 */

    printf("== VM Resource Monitor 시작: VM=%s 서버=%s:%d 주기=%d초 임계치=%.1f%%\n",
           vm_id, server_ip, port, interval, threshold);

    /* CPU 는 두 시점의 차이로 계산하므로 기준값을 먼저 잡는다 */
    CpuSample prev;
    if (read_cpu(&prev) < 0) {
        fprintf(stderr, "/proc/stat 읽기 실패\n");
        return 1;
    }
    sleep(1);

    int fd = -1;
    while (g_running) {
        /* 서버가 연결을 닫았으면 이번 주기에 바로 다시 연결한다 */
        if (fd >= 0 && peer_closed(fd)) {
            if (errno) printf("[CONN] 서버와의 연결이 끊김: %s → 재연결 시도\n", strerror(errno));
            else       printf("[CONN] 서버가 연결을 닫음 → 재연결 시도\n");
            close(fd);
            fd = -1;
        }

        /* 연결이 없으면 (처음 또는 끊긴 뒤) 다시 연결 시도 */
        if (fd < 0) {
            fd = connect_server(server_ip, port);
            if (fd >= 0) printf("[CONN] 서버 연결 성공 (%s:%d)\n", server_ip, port);
            else         printf("[CONN] 서버 연결 실패: %s → 다음 주기에 재시도\n", strerror(errno));
        }

        /* 1단계: 수집 */
        double usage_v[3] = { cpu_usage(&prev), mem_usage(), disk_usage("/") };
        const char *names[3] = { "CPU", "MEM", "DISK" };

        char ts[40];
        now_iso8601(ts, sizeof(ts));
        printf("[%s] CPU %6.2f%% | MEM %6.2f%% | DISK %6.2f%%\n",
               ts, usage_v[0], usage_v[1], usage_v[2]);

        /* 사용량 보고 메시지 */
        char msg[MSG_MAX];
        snprintf(msg, sizeof(msg), "TYPE=METRIC|VM=%s|CPU=%.2f|MEM=%.2f|DISK=%.2f|TIME=%s\n",
                 vm_id, usage_v[0], usage_v[1], usage_v[2], ts);
        if (send_line(&fd, msg) < 0 && fd < 0)
            printf("  [SEND] 사용량 전송 실패 (서버 미연결)\n");

        /* 1단계 분석 + 2단계: 임계치를 넘은 리소스마다 확장 요청 */
        for (int i = 0; i < 3; i++) {
            if (usage_v[i] < 0 || usage_v[i] <= threshold) continue;

            snprintf(msg, sizeof(msg),
                     "TYPE=SCALE_REQ|VM=%s|RES=%s|USAGE=%.2f|THRESHOLD=%.2f|TIME=%s\n",
                     vm_id, names[i], usage_v[i], threshold, ts);
            int ok = (send_line(&fd, msg) == 0);
            printf("  [ALERT] %s %.2f%% > %.1f%% → 확장 요청 %s\n",
                   names[i], usage_v[i], threshold, ok ? "전송" : "전송 실패 (서버 미연결)");
        }

        /* 주기만큼 대기 (1초씩 쪼개서 Ctrl+C 에 바로 반응) */
        for (int s = 0; s < interval && g_running; s++) sleep(1);
    }

    if (fd >= 0) close(fd);
    printf("== VM Resource Monitor 종료\n");
    return 0;
}
