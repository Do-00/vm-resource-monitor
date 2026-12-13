<div align="center">

# VM Resource Monitor

**VM 리소스 모니터링 및 확장 요청 시스템**

여러 VM의 CPU·메모리·디스크를 지켜보다가, 60%를 넘는 순간 중앙 서버에 확장을 요청합니다.
<br/>외부 라이브러리 없이 **C와 리눅스 소켓 API만으로** 구현했습니다.

![C](https://img.shields.io/badge/C-gcc%2013-00599C?logo=c&logoColor=white)
![Linux](https://img.shields.io/badge/Linux-Ubuntu%2024.04-E95420?logo=ubuntu&logoColor=white)
![KVM](https://img.shields.io/badge/KVM-libvirt-FF6600)
![Build](https://img.shields.io/badge/build--Wall%20--Wextra-0%20warnings-2ea44f)

</div>

---

## 목차

- [한눈에 보기](#한눈에-보기)
- [구성](#구성)
- [실행 화면](#실행-화면)
- [빠르게 시작하기](#빠르게-시작하기)
- [메시지 프로토콜](#메시지-프로토콜)
- [설계에서 고민한 것들](#설계에서-고민한-것들)
- [검증: 13개 시나리오](#검증-13개-시나리오)
- [알려진 한계와 개선 방향](#알려진-한계와-개선-방향)
- [보안 메모](#보안-메모)
- [폴더 구조](#폴더-구조)

---

## 한눈에 보기

| | |
| --- | --- |
| **무엇을** | VM마다 CPU·MEM·DISK 사용률을 5초마다 측정하고, 임계치(60%)를 넘은 리소스마다 확장 요청을 보낸다 |
| **어떻게** | 클라이언트 `vm_monitor` → TCP → 서버 `monitor_server`. 서버는 `poll()` 하나로 여러 VM을 동시에 처리한다 |
| **무엇이 남나** | 모든 보고와 요청이 CSV로 쌓이고, VM별 상태(ONLINE / STALE / OFFLINE)를 10초마다 상태표로 보여준다 |
| **얼마나 튼튼한가** | 서버 종료·VM 정지·네트워크 차단·잘못된 입력까지 13개 시나리오로 검증했다 |

---

## 구성

```mermaid
flowchart LR
    subgraph host["호스트 · Ubuntu 26.04 · KVM/libvirt"]
        direction LR
        c1["mon-client1<br/><b>vm_monitor</b>"]
        c2["mon-client2<br/><b>vm_monitor</b>"]
        sw(["virbr0<br/>가상 스위치 · NAT"])
        s["mon-server<br/><b>monitor_server</b> :9000"]
        d[("data/<br/>metrics.csv<br/>scale_requests.csv<br/>server.log<br/>status.txt")]
        c1 -- "METRIC · SCALE_REQ" --> sw
        c2 -- "METRIC · SCALE_REQ" --> sw
        sw --> s --> d
    end
```

| 구성 요소 | 파일 | 역할 |
| --- | --- | --- |
| 모니터링 프로세스 | `vm_monitor.c` | 각 VM에서 사용률을 측정해 보고하고, 임계치를 넘은 리소스마다 확장 요청 |
| 모니터링 서버 | `monitor_server.c` | 메시지 검증·저장, VM별 상태와 요청 이력 관리, 상태표 출력 |
| 실험 환경 | `setup-vms.sh` · `cleanup-vms.sh` | VM 3대를 한 번에 만들고, 끝나면 흔적 없이 지움 |

---

## 실행 화면

메모리 부하(450MB)를 건 `mon-client1`의 화면입니다. 메모리와 함께 CPU도 60%를 넘어, 두 리소스의 요청이 각각 나갑니다.

```text
[2026-11-23T11:42:45+0000] CPU  53.19% | MEM  81.05% | DISK  29.43%
  [ALERT] MEM 81.05% > 60.0% → 확장 요청 전송
[2026-11-23T11:42:50+0000] CPU 100.00% | MEM  86.76% | DISK  29.43%
  [ALERT] CPU 100.00% > 60.0% → 확장 요청 전송
  [ALERT] MEM 86.76% > 60.0% → 확장 요청 전송
```

같은 시각 서버의 상태표입니다. `SCALE(C/M/D)`는 리소스별 누적 요청 수입니다.

```text
==================== VM 모니터링 상태 (2026-11-23T11:43:01+0000) ====================
VM           IP               STATUS      CPU%    MEM%   DISK% REPORTS SCALE(C/M/D)  LAST_SCALE_REQ
mon-client1  192.168.122.150  ONLINE    100.00   85.04   29.43      43        6/4/0  MEM 85.04% @2026-11-23T11:43:00+0000
mon-client2  192.168.122.136  ONLINE      0.00   32.45   29.44      43        0/0/0  -
잘못된 메시지: 0건 | 저장 위치: data/
```

---

## 빠르게 시작하기

```bash
# 빌드 (의존성 없음, 경고 0)
gcc -Wall -Wextra -O2 -o monitor_server monitor_server.c
gcc -Wall -Wextra -O2 -o vm_monitor     vm_monitor.c

# 서버 VM
./monitor_server 9000                  # <포트> [상태 출력 주기(초)=10]

# 각 클라이언트 VM
./vm_monitor 192.168.122.137 9000      # <서버IP> <포트> [주기(초)=5] [임계치(%)=60]
```

서버는 실행한 폴더의 `data/`에 결과를 남깁니다.

| 파일 | 내용 |
| --- | --- |
| `metrics.csv` | 모든 사용량 보고 (받은 시각, 보낸 IP, VM, CPU, MEM, DISK, 보낸 시각) |
| `scale_requests.csv` | 모든 확장 요청 |
| `server.log` | 접속 · 등록 · 종료 · 잘못된 메시지 이벤트 |
| `status.txt` | 가장 최근 상태표 |

---

## 메시지 프로토콜

한 줄(`\n`)이 메시지 하나인 `KEY=VALUE` 텍스트 형식입니다. TCP는 메시지 경계가 없기 때문에, 서버는 연결마다 버퍼를 두고 줄바꿈이 올 때까지 모았다가 처리합니다.

```text
TYPE=METRIC|VM=mon-client1|CPU=91.82|MEM=35.52|DISK=29.43|TIME=2026-11-23T11:41:15+0000
TYPE=SCALE_REQ|VM=mon-client1|RES=CPU|USAGE=91.82|THRESHOLD=60.00|TIME=2026-11-23T11:41:15+0000
```

| 필드 | 의미 |
| --- | --- |
| `VM` | VM 식별자 (호스트명 자동 사용) |
| `RES` | 리소스 종류: `CPU` · `MEM` · `DISK` |
| `USAGE` | 사용률 (%) |
| `THRESHOLD` | 판단 기준. '초과(>)'라서 정확히 60.00%면 요청하지 않음 |
| `TIME` | 요청 시각 (ISO 8601, UTC 오프셋 포함) |

---

## 설계에서 고민한 것들

| 결정 | 이유 |
| --- | --- |
| CPU는 `/proc/stat`을 **두 번** 읽어 차이로 계산 | 값이 부팅 후 누적이라 한 번만 읽으면 '평생 평균'이 나온다 |
| 메모리는 `MemFree`가 아니라 **`MemAvailable`** | 리눅스는 남는 메모리를 캐시로 쓰므로 `MemFree`만 보면 늘 부족해 보인다 |
| 디스크는 **`df`와 같은 식** | root 예약 공간(약 5%)을 빼야 사람이 보는 숫자와 맞는다 (측정 29.43% ↔ `df` 30%) |
| 상태를 **ONLINE / STALE / OFFLINE** 세 가지로 | 프로세스가 멈추거나 망이 조용히 끊기면 TCP 연결은 살아 보인다. '연결은 있는데 보고가 없음'을 따로 표시해야 한다 |
| 단일 프로세스 **`poll()`** 서버 | VM 수십 대 규모에서는 스레드 없이 충분하고, 공유 상태 동기화 문제가 생기지 않는다 |

### "보냈다"와 "도착했다"는 다르다

서버가 종료되면 커널이 클라이언트에 FIN을 보냅니다. 이걸 모르고 `send()`하면 첫 메시지는 커널 버퍼에 들어가는 것만으로 **성공**이 되고, 실제로는 사라집니다. 그래서 매 주기 전송 전에, 데이터를 소비하지 않고 엿보기만 해서 연결 상태를 확인합니다.

```c
static int peer_closed(int fd)
{
    char c;
    ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) { errno = 0; return 1; }                             /* 서버가 정상 종료(FIN) */
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return 1;  /* RST 등 오류 */
    return 0;                                                        /* 아직 연결됨 */
}
```

> 서버를 강제로 내린 시나리오에서 유실 **0건**.

### 상대가 아무 말 없이 사라질 때

VM이 통째로 멈추거나 네트워크가 조용히 끊기면 FIN도 RST도 오지 않습니다. 리눅스 기본값으로는 재전송을 15분 가까이 이어가기 때문에, 양쪽에 시간 제한을 직접 걸었습니다.

| 쪽 | 설정 | 효과 |
| --- | --- | --- |
| 클라이언트 | `SO_SNDTIMEO` 3초 | 서버가 없을 때 연결 시도가 2분씩 멈추지 않음 |
| 클라이언트 | `TCP_USER_TIMEOUT` 10초 | 확인(ACK) 안 된 데이터가 10초 넘으면 커널이 연결을 끊음 |
| 서버 | keepalive 10초 + 5초 × 3 | 응답 없는 클라이언트를 최대 약 25초 안에 정리 |

```mermaid
sequenceDiagram
    participant C as vm_monitor
    participant S as monitor_server
    C->>S: METRIC (12:14:01)
    Note over C,S: 12:14:05 네트워크 차단
    C--xS: METRIC (12:14:06 · 11 · 16) 유실
    Note over S: 12:14:21 STALE
    Note over C: 12:14:21 연결 끊김 감지
    Note over S: 12:14:27 keepalive 실패 → 연결 정리 → OFFLINE
    Note over C,S: 12:15:05 차단 해제
    C->>S: 재연결 · METRIC (12:15:10)
```

> 감지에는 10~15초가 걸리고, 그동안 보낸 메시지는 잃습니다. 감지만으로는 막을 수 없는 부분이라 [한계](#알려진-한계와-개선-방향)에 정리했습니다.

### NaN은 범위 검사를 통과한다

`strtod("nan")`은 NaN을 돌려주는데, NaN은 **어떤 비교도 거짓**이라 `d < 0 || d > 100`으로는 걸러지지 않습니다. 조건을 뒤집어서 씁니다.

```c
if (end == v || *end != '\0' || !(d >= 0.0 && d <= 100.0)) return -1;
```

---

## 검증: 13개 시나리오

서버 1대 + 클라이언트 2대를 계속 띄운 채, 약 40분 동안 시나리오를 이어서 진행했습니다.

| # | 시나리오 | 결과 | |
| --- | --- | --- | :---: |
| 1 | 서버 시작, 클라이언트 2대 접속 | 두 VM 자동 등록 | ✅ |
| 2 | CPU 부하 | 0.2% → 91.8% → 100%, 요청 3건 | ✅ |
| 3 | 메모리 부하 450MB | MEM 81~87%, MEM 4건 + CPU 3건 | ✅ |
| 4 | 디스크 3.5GB 채우기 | 29.4% → 69.0%, 요청 4건 | ✅ |
| 5 | CPU 경계값 50% / 75% | 50%대 요청 0건, 75%대만 3건 | ✅ |
| 6 | 잘못된 메시지 9종 | 9건 모두 거부, 가짜 VM 등록 0건 | ✅ |
| 7 | 클라이언트 프로세스 정지 | STALE 표시 후 재개 시 ONLINE | ✅ |
| 8 | 서버 종료 | 다음 주기에 감지, 측정 계속, 유실 0건 | ✅ |
| 9 | 서버 재시작 | 1~2초 안에 자동 재연결 | ✅ |
| 10 | 서버 VM 일시정지 | 약 10초 뒤 감지, VM당 2건 유실, 재개 후 재연결 | ⚠️ |
| 11 | 클라이언트 네트워크 60초 차단 | STALE → OFFLINE, 3건 유실, 해제 후 재연결 | ⚠️ |
| 12–13 | 정상 종료 | 즉시 OFFLINE, 마지막 상태 저장 | ✅ |

✅ 기대대로 동작 · ⚠️ 감지·복구는 됐지만 감지 전 메시지 유실

**수치로 보면**
- `metrics.csv` 858행 · `scale_requests.csv` 17행 (CPU 9 · MEM 4 · DISK 4) — 클라이언트가 출력한 요청 수와 정확히 일치
- 클라이언트 ↔ 서버 왕복 지연 평균 **0.458ms** (ping)
- 본 실험 뒤 별도로 확인: 잘못된 서버 IP는 시작 즉시 종료, 같은 이름의 가짜 보고는 `[WARN]` 경고

**계획에 없던 발견** — 첫 실험 도중 Ubuntu 자동 보안 업데이트가 돌아, 부하를 주지 않은 VM에서 확장 요청이 나갔습니다. 실험 데이터에서는 제외하고 다시 실험했지만, 모니터가 **예상 밖의 실제 부하를 잡아낸** 사례이기도 합니다.

---

## 알려진 한계와 개선 방향

모두 실험에서 직접 확인한 것입니다.

| 한계 | 개선 방향 |
| --- | --- |
| 부하가 이어지는 동안 5초마다 같은 요청을 반복 | 요청 후 대기 시간(cooldown), 내려갈 때 더 낮은 기준(hysteresis) |
| 순간적인 튐 하나에도 요청 | N회 연속 초과 또는 이동 평균으로 판단 |
| 상대가 조용히 사라지면 감지 전 10~15초의 메시지 유실 | 서버 ACK + 미확인 메시지 보관·재전송 + 일련번호 중복 제거 |
| 서버가 재시작하면 카운터 초기화 | 시작 시 CSV에서 복원하거나 DB 사용 |
| STALE 판정에 벽시계 사용 → 시계 보정 순간 오판 | 경과 시간은 `CLOCK_MONOTONIC`으로 계산 |
| STALE 기준 15초 고정 → 보고 주기를 길게 하면 보고 사이마다 STALE | 기준을 주기의 배수로 |
| 같은 이름의 가짜 보고도 경고만 하고 반영 | 아래 '보안 메모'의 인증 |

## 보안 메모

> [!WARNING]
> 노트북 안의 내부 NAT 네트워크에서만 실험했습니다. 이대로 외부에 노출하면 안 됩니다.

- **접근 제어 없음** — 포트로 들어오는 연결을 모두 받는다 → 방화벽이나 클라우드 보안 그룹으로 모니터링 대상만 허용
- **인증 없음** — 메시지의 VM 이름을 그대로 믿는다 → VM별 키로 서명(HMAC)하거나 TLS 클라이언트 인증
- **평문 TCP** — 도청·변조 가능 → TLS

---

## 폴더 구조

```text
.
├── README.md
├── vm_monitor.c        # 모니터링 프로세스
├── monitor_server.c    # 모니터링 서버
├── setup-vms.sh        # 실험용 VM 3대 생성 (cloud-init, SSH 키 인증만 허용)
└── cleanup-vms.sh      # 실험용 VM · 디스크 · 베이스 이미지 · known_hosts 기록 삭제
```

<div align="center">
<sub>클라우드컴퓨팅 과목 과제 · 2026년 2학기</sub>
</div>
