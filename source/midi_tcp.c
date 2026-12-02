/*
 * midi_tcp - TCP MIDI bridge for Korg Kronos and Nautilus
 *
 * Listens on TCP port 9875 (same as Korg's MIDID).
 * Inbound:  TCP -> /proc/.midi_in (kernel module injection)
 * Outbound: /proc/.midi_ring -> TCP
 *
 * MIDI output is sent to the daemon's loopback capture and one external client.
 * Channel and system-common messages are parsed and sent whole; real-time bytes pass
 * through immediately.  SysEx is the exception: it is STREAMED in <=1 KB chunks
 * (and flushed again at F7) rather than buffered whole, so an arbitrarily large
 * object - a full Set List dump is ~79 KB - crosses the bridge with no size cap
 * and a client's activity/keepalive stays fed through a multi-second transfer;
 * clients reassemble F0..F7 across chunk boundaries (see parser_feed).  When
 * screenremote supplies its current stream owner, only that host may connect
 * externally; a new stream owner revokes a different external MIDI client.
 *
 * Usage: midi_tcp [-p port] [-d] [-s] [-o owner_fd] [-l log_path]
 *   -p port  TCP port (default 9875)
 *   -d       debug output
 *   -s       don't daemonize
 *   -o fd    read stream-owner IPv4 addresses from this inherited pipe
 *   -l path  close-reason log (default /korg/rw/tmp/midi_tcp.log; empty disables)
 */

#define _LARGEFILE64_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <arpa/inet.h>
#include "midi_source_merge.h"

#ifndef SO_SNDBUFFORCE
#define SO_SNDBUFFORCE 32   /* set SO_SNDBUF past wmem_max (needs CAP_NET_ADMIN/root) */
#endif

#define MAX_CLIENTS 2
#define INTERNAL_CLIENT 0
#define EXTERNAL_CLIENT 1
#define LISTEN_BACKLOG 8

/* Drain cadence for non-SysEx MIDI out (see the main loop's adaptive timeout). */
#define WARM_POLL_US 5000   /* 200 Hz */
#define WARM_POLLS   60     /* ~0.3 s at WARM_POLL_US */

static int debug = 0;
static volatile int running = 1;

static void sighandler(int sig) { running = 0; }

/* ------------------------------------------------------------------ */
/*  Client state                                                        */
/* ------------------------------------------------------------------ */

static int client_fds[MAX_CLIENTS];
static uint32_t client_ips[MAX_CLIENTS];
static int num_clients = 0;
static int midi_fd = -1;
static const char *close_log_path = "/korg/rw/tmp/midi_tcp.log";

/* Two bounded files, no payloads, flushes or per-drain logging. File errors
 * must not stop MIDI. O_NONBLOCK/O_NOFOLLOW also reject FIFOs and symlinks. */
#define CLOSE_LOG_LIMIT (1024 * 1024)
static int close_log_stat(int fd, struct stat64 *st)
{
#if defined(__i386__) && defined(SYS_fstat64)
    /* Modern glibc fstat fails with EINVAL on the 2.6.32 target. Use its
     * native stat64 syscall rather than libc's newer-kernel emulation. */
    return syscall(SYS_fstat64, fd, st);
#else
    return fstat64(fd, st);
#endif
}

static void log_client_close(int fd, int slot, const char *reason,
                             int requested, ssize_t result, int error)
{
    int saved_errno = errno, log_fd, queued = -1, sndbuf = -1;
    struct sockaddr_in peer;
    socklen_t size = sizeof(peer);
    struct stat64 st;
    struct timespec mono;
    char ip[INET_ADDRSTRLEN] = "unknown", line[384], backup[4096];
    unsigned int port = 0;
    int len;
    if (!close_log_path || !*close_log_path)
        return;
    if (getpeername(fd, (struct sockaddr *)&peer, &size) == 0) {
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        port = ntohs(peer.sin_port);
    }
    ioctl(fd, TIOCOUTQ, &queued);
    size = sizeof(sndbuf);
    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, &size);
    mono.tv_sec = mono.tv_nsec = 0;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    len = snprintf(line, sizeof(line),
        "time=%ld mono=%ld.%03ld pid=%ld slot=%d peer=%s:%u reason=%s "
        "requested=%d result=%ld errno=%d outq=%d sndbuf=%d\n",
        (long)time(NULL), (long)mono.tv_sec, mono.tv_nsec / 1000000,
        (long)getpid(), slot, ip, port, reason, requested, (long)result,
        error, queued, sndbuf);
    log_fd = open(close_log_path, O_WRONLY | O_APPEND | O_CREAT |
                  O_NONBLOCK | O_NOFOLLOW, 0600);
    if (log_fd < 0) goto done;
    if (close_log_stat(log_fd, &st) < 0 || !S_ISREG(st.st_mode) ||
            st.st_uid != geteuid() || st.st_nlink != 1) {
        close(log_fd);
        goto done;
    }
    if (st.st_size + len > CLOSE_LOG_LIMIT) {
        close(log_fd);
        if (snprintf(backup, sizeof(backup), "%s.1", close_log_path) >= (int)sizeof(backup) ||
                rename(close_log_path, backup) < 0)
            goto done;
        log_fd = open(close_log_path, O_WRONLY | O_APPEND | O_CREAT |
                      O_NONBLOCK | O_NOFOLLOW, 0600);
        if (log_fd < 0) goto done;
        if (close_log_stat(log_fd, &st) < 0 || !S_ISREG(st.st_mode) ||
                st.st_uid != geteuid() || st.st_nlink != 1 ||
                st.st_size + len > CLOSE_LOG_LIMIT) {
            close(log_fd);
            goto done;
        }
    }
    if (len > 0 && len < (int)sizeof(line))
        (void)write(log_fd, line, (size_t)len);
    close(log_fd);
done:
    errno = saved_errno;
}

static void close_client(int slot, const char *reason, int requested,
                          ssize_t result, int error)
{
    if (client_fds[slot] < 0) return;
    log_client_close(client_fds[slot], slot, reason, requested, result, error);
    close(client_fds[slot]);
    client_fds[slot] = -1;
    if (num_clients > 0) num_clients--;
}

static void broadcast(const uint8_t *buf, int len)
{
    int i;
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (client_fds[i] < 0)
            continue;
        ssize_t n = send(client_fds[i], buf, len, MSG_DONTWAIT);
        if (n != len) {
            /* Short send or EAGAIN: this client's socket buffer is full (it has
             * fallen behind), so a hole has just been punched in its byte stream -
             * which would corrupt an in-flight SysEx dump.  We must NOT block the
             * drain waiting for it, so drop the client instead of silently corrupting
             * it; it can reconnect and re-request.  (The 256 KB SO_SNDBUFFORCE buffer
             * absorbs momentary stalls, so reaching here means a sustained stall.) */
            close_client(i, n < 0 ? "send_error" : "send_short", len, n,
                         n < 0 ? errno : 0);
        }
    }
}

/* ------------------------------------------------------------------ */
/*  MIDI output reader - /proc/.midi_ring                              */
/* ------------------------------------------------------------------ */

struct midi_out_reader {
    int ring_fd;
    int valid;
    int tagged;
};

static int setup_midi_out(struct midi_out_reader *r) {
    memset(r, 0, sizeof(*r));
    r->ring_fd = open("/proc/.midi_ring_sources", O_RDWR);
    if (r->ring_fd >= 0)
        r->tagged = 1;
    else if (errno == ENOENT) {
        r->ring_fd = open("/proc/.midi_ring", O_RDWR);
        if (r->ring_fd >= 0)
            fprintf(stderr, "midi_tcp: legacy MIDI capture has no source framing\n");
    }
    if (r->ring_fd < 0) {
        if (debug) fprintf(stderr, "MIDI Out: /proc/.midi_ring unavailable\n");
        return -1;
    }
    r->valid = 1;
    if (debug) fprintf(stderr, "MIDI Out: using /proc/.midi_ring\n");
    return 0;
}

static int read_midi_out(struct midi_out_reader *r, uint8_t *buf, int maxlen) {
    if (r->ring_fd < 0) return 0;
    return read(r->ring_fd, buf, maxlen);
}

static void reset_midi_out(struct midi_out_reader *r) {
    if (r->ring_fd >= 0)
        write(r->ring_fd, "R", 1);
}

/* ------------------------------------------------------------------ */
/*  MIDI parser                                                         */
/* ------------------------------------------------------------------ */

/* Total message length (including status) for channel messages 0x8n-0xEn.
 * Index = (status >> 4) & 0x07. */
static const int chan_msg_len[7] = {
    3,  /* 0x8n Note Off */
    3,  /* 0x9n Note On */
    3,  /* 0xAn Poly Aftertouch */
    3,  /* 0xBn Control Change */
    2,  /* 0xCn Program Change */
    2,  /* 0xDn Channel Aftertouch */
    3,  /* 0xEn Pitch Bend */
};

/* Length for system-common messages 0xF1-0xF6.
 * Index = b & 0x0F (1=F1 .. 6=F6). */
static const int syscom_len[7] = {
    0,  /* unused */
    2,  /* 0xF1 MTC Quarter Frame */
    3,  /* 0xF2 Song Position */
    2,  /* 0xF3 Song Select */
    1,  /* 0xF4 undefined */
    1,  /* 0xF5 undefined */
    1,  /* 0xF6 Tune Request */
};

/* SysEx is streamed to clients in small chunks, NOT buffered as a whole message.
 * A large object dump - a Kronos Set List is ~79 KB - must traverse the bridge
 * without any size cap, and the client's activity-based keepalive needs to see
 * bytes arriving throughout the multi-second transfer.
 *
 * The old design buffered the entire F0...F7 and broadcast once, on F7, into a
 * 64 KB buffer.  That broke large dumps two ways: (1) at 64 KB the length guard
 * also blocked the terminating F7, so the client received a truncated chunk that
 * never completed into a message; (2) nothing was sent until the whole transfer
 * finished, so the client's no-response timer fired mid-dump.  Now we flush every
 * SYSEX_FLUSH_AT bytes and again on F7; the client's MIDI parser reassembles
 * across chunk boundaries (only the first chunk carries F0, only the last F7). */
#define SYSEX_BUF_SIZE 4096
#define SYSEX_FLUSH_AT 1024

struct midi_parser {
    uint8_t  buf[SYSEX_BUF_SIZE];
    int      len;
    int      expected;
    int      in_sysex;
    int      saw_sysex;       /* set whenever a SysEx byte is consumed; the main
                               * loop clears it before each read to pick the
                               * drain cadence (see fast_polls/warm_polls) */
    uint8_t  running_status;
};

static void parser_init(struct midi_parser *p) {
    memset(p, 0, sizeof(*p));
}

/* Feed one byte through the parser.  Broadcasts a complete MIDI message to
 * all connected clients as soon as one is assembled.  Real-time bytes
 * (0xF8-0xFF) are emitted immediately without disturbing parser state, so
 * they are correctly interleaved even inside a SysEx message. */
static void parser_feed(struct midi_parser *p, uint8_t b)
{
    /* Real-time: single byte, broadcast immediately. */
    if (b >= 0xF8) {
        if (debug)
            fprintf(stderr, "MIDI->TCP 1 byte (rt): %02x\n", b);
        broadcast(&b, 1);
        return;
    }

    /* SysEx end: emit the final chunk (carrying F7) and reset.  len is always
     * < SYSEX_FLUSH_AT here (a full chunk was flushed the moment it filled), so
     * there is room for the F7 - the old 64 KB truncation that dropped it is gone. */
    if (b == 0xF7) {
        if (p->in_sysex) {
            p->saw_sysex = 1;
            p->buf[p->len++] = b;
            if (debug) {
                int j;
                fprintf(stderr, "MIDI->TCP %d bytes (SysEx end):", p->len);
                for (j = 0; j < p->len && j < 16; j++)
                    fprintf(stderr, " %02x", p->buf[j]);
                if (p->len > 16) fprintf(stderr, " ...");
                fprintf(stderr, "\n");
            }
            broadcast(p->buf, p->len);
            p->len = 0;
            p->in_sysex = 0;
            p->running_status = 0;
        }
        return;
    }

    /* Aborting status byte inside SysEx.  Real-time (0xF8-0xFF) and the terminator
     * 0xF7 are handled above, so a byte with bit 7 set here (0x80-0xF6) is a status
     * byte that, per the MIDI spec, ends the current SysEx.  Without this the parser
     * would treat it as SysEx data and - because output is chunked - flush the
     * following channel traffic to clients as SysEx garbage, and never leave
     * in_sysex.  Flush any pending body and emit an 0xF7 so clients don't wedge in
     * their own SysEx reassembly either, then fall through to process b as a new
     * status byte. */
    if (p->in_sysex && (b & 0x80)) {
        uint8_t f7 = 0xF7;
        if (p->len > 0) broadcast(p->buf, p->len);
        broadcast(&f7, 1);
        p->len = 0;
        p->in_sysex = 0;
        p->running_status = 0;
    }

    /* SysEx body: accumulate and stream out in SYSEX_FLUSH_AT-sized chunks so a
     * large dump traverses the bridge live rather than being buffered whole.  The
     * flush keeps in_sysex set and re-emits no F0/F7 - the client parser stays in
     * its SysEx state and reassembles the chunks into one message. */
    if (p->in_sysex) {
        p->saw_sysex = 1;
        p->buf[p->len++] = b;
        if (p->len >= SYSEX_FLUSH_AT) {
            broadcast(p->buf, p->len);
            p->len = 0;
        }
        return;
    }

    /* New status byte. */
    if (b & 0x80) {
        if (b == 0xF0) {
            p->in_sysex = 1;
            p->saw_sysex = 1;
            p->len = 0;
            p->buf[p->len++] = b;
            p->running_status = 0;
            p->expected = 0;
            return;
        }

        if (b >= 0xF1 && b <= 0xF6) {
            /* System common - cancels running status. */
            int slen = syscom_len[b & 0x0F];
            p->running_status = 0;
            p->buf[0] = b;
            p->len = 1;
            p->expected = slen;
            if (slen == 1) {
                if (debug) fprintf(stderr, "MIDI->TCP 1 byte (syscom): %02x\n", b);
                broadcast(p->buf, 1);
                p->len = 0;
            }
            return;
        }

        /* Channel message (0x80-0xEF). */
        p->running_status = b;
        p->expected = chan_msg_len[(b >> 4) & 0x07];
        p->buf[0] = b;
        p->len = 1;
        return;
    }

    /* Data byte. */

    /* Apply running status when starting a new message without an explicit status. */
    if (p->len == 0) {
        if (!p->running_status)
            return;
        p->expected = chan_msg_len[(p->running_status >> 4) & 0x07];
        p->buf[0] = p->running_status;
        p->len = 1;
    }

    if (p->expected > 0 && p->len < p->expected) {
        p->buf[p->len++] = b;
        if (p->len == p->expected) {
            if (debug) {
                int j;
                fprintf(stderr, "MIDI->TCP %d bytes:", p->len);
                for (j = 0; j < p->len && j < 16; j++)
                    fprintf(stderr, " %02x", p->buf[j]);
                fprintf(stderr, "\n");
            }
            broadcast(p->buf, p->len);
            /* Keep running_status; reset len so next data byte re-uses it. */
            p->len = 0;
        }
    }
}

static void parser_emit(void *opaque, uint8_t byte)
{
    parser_feed((struct midi_parser *)opaque, byte);
}

/* ------------------------------------------------------------------ */
/*  main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[]) {
    int port = 9875;
    int foreground = 0;
    int opt;
    int server_fd;
    int i;
    int owner_fd = -1;
    uint32_t owner_ip = 0;
    struct sockaddr_in addr;
    struct midi_out_reader midi_out;
    const char *exit_reason = "shutdown_signal";
    int exit_error = 0;

    /* CPU placement is INHERITED from screenremote across fork+exec and must
     * not be set here. screenremote's pick_cpu_affinity() derives the mask from
     * the live RTAI task map; a fixed {0,1} is right on a Kronos but puts this
     * poller on the OA control-task core (CPU0) on a Nautilus. */
    struct midi_parser parser;
    static struct midi_source_merge source_merge;
    struct midi_source_records source_records;
    int discard_after_fault = 0;
    uint8_t buf[4096];

    while ((opt = getopt(argc, argv, "p:dso:l:")) != -1) {
        switch (opt) {
        case 'p': port = atoi(optarg); break;
        case 'd': debug = 1; break;
        case 's': foreground = 1; break;
        case 'o': owner_fd = atoi(optarg); break;
        case 'l': close_log_path = optarg; break;
        }
    }

    if (owner_fd >= 0) {
        int flags = fcntl(owner_fd, F_GETFL, 0);
        if (owner_fd >= FD_SETSIZE || flags < 0 ||
                fcntl(owner_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            fprintf(stderr, "midi_tcp: invalid owner pipe\n");
            return 1;
        }
    }

    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);
    signal(SIGPIPE, SIG_IGN);

    for (i = 0; i < MAX_CLIENTS; i++) client_fds[i] = -1;

    if (setup_midi_out(&midi_out) < 0)
        fprintf(stderr, "Warning: MIDI output monitoring unavailable\n");

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); return 1; }

    int reuse = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }

    if (listen(server_fd, LISTEN_BACKLOG) < 0) { perror("listen"); return 1; }

    if (!foreground) {
        if (fork() > 0) _exit(0);
        setsid();
    }

    parser_init(&parser);
    midi_source_merge_init(&source_merge);
    memset(&source_records, 0, sizeof(source_records));

    fprintf(stderr, "midi_tcp: listening on port %d%s (one external client) "
            "[sysex-streaming flush=%d]\n",
            port, midi_out.valid ? " (midi_ring)" : " (no MIDI out)",
            SYSEX_FLUSH_AT);

    int fast_polls = 0;   /* >0 = poll /proc/.midi_ring at 1 ms; re-armed on SysEx flow */
    int warm_polls = 0;   /* >0 = poll at WARM_POLL_US; re-armed on any other MIDI flow */
    while (running) {
        fd_set rfds;
        struct timeval tv;
        int maxfd = server_fd;

        FD_ZERO(&rfds);
        FD_SET(server_fd, &rfds);
        if (owner_fd >= 0) {
            FD_SET(owner_fd, &rfds);
            if (owner_fd > maxfd) maxfd = owner_fd;
        }
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (client_fds[i] >= 0) {
                FD_SET(client_fds[i], &rfds);
                if (client_fds[i] > maxfd) maxfd = client_fds[i];
            }
        }

        /* Adaptive outbound-drain rate.  Polling /proc/.midi_ring at a fixed 1 kHz
         * makes this process wake 1000x/sec; on the Kronos's RTAI kernel that many
         * timer events through the RT interrupt pipeline starves the real-time audio
         * engine under load and freezes EVA (confirmed: killing this poller un-froze
         * it).  So poll slowly (20 ms) when idle and only burst to 1 ms while a
         * SysEx dump is actually flowing - a dump keeps re-arming fast_polls, so it
         * drains at full speed, then settles back to the low-impact idle rate.
         * Inbound client data (dump requests) wakes select() immediately regardless
         * of the timeout.
         *
         * Three tiers, not two.  screenremote loads midi_bridge with tap_shared=1
         * and is itself a permanent client here, so ordinary performance traffic
         * (notes, CC, bend) reaches this loop whenever someone plays.  Re-arming
         * the 1 ms burst on ANY byte meant the poller ran at 1 kHz for as long as
         * the keyboard was in use - the exact load described above.  Channel
         * messages are a few bytes each and need neither the throughput nor the
         * latency of a 1 MB/s dump, so they get the warm tier instead. */
        tv.tv_sec = 0;
        if (fast_polls > 0)      { tv.tv_usec = 1000;         fast_polls--; }
        else if (warm_polls > 0) { tv.tv_usec = WARM_POLL_US; warm_polls--; }
        else                       tv.tv_usec = 20000;

        int ret = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (ret < 0) {
            if (errno == EINTR) continue;
            exit_reason = "select_error";
            exit_error = errno;
            break;
        }

        if (owner_fd >= 0 && FD_ISSET(owner_fd, &rfds)) {
            uint32_t next;
            ssize_t n;
            int changed = 0;
            while ((n = read(owner_fd, &next, sizeof(next))) == (ssize_t)sizeof(next)) {
                owner_ip = next;
                changed = 1;
                if (owner_ip != 0 && client_fds[EXTERNAL_CLIENT] >= 0 &&
                        client_ips[EXTERNAL_CLIENT] != owner_ip) {
                    close_client(EXTERNAL_CLIENT, "owner_revoke", 0, 0, 0);
                    if (num_clients == 0 && midi_fd >= 0) {
                        close(midi_fd);
                        midi_fd = -1;
                    }
                }
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) ||
                    n > 0) {
                exit_reason = "owner_pipe_invalid";
                exit_error = n < 0 ? errno : 0;
                break;
            }
            if (changed) {
                /* Rebuild select's fd set after revoking a socket. */
                continue;
            }
        }

        /* Reserve one slot each for internal capture and the external client. */
        if (FD_ISSET(server_fd, &rfds)) {
            struct sockaddr_in caddr;
            socklen_t clen = sizeof(caddr);
            int new_fd = accept(server_fd, (struct sockaddr *)&caddr, &clen);
            if (new_fd >= 0) {
                int slot = ntohl(caddr.sin_addr.s_addr) == INADDR_LOOPBACK
                    ? INTERNAL_CLIENT : EXTERNAL_CLIENT;
                if (client_fds[slot] >= 0 ||
                        (slot == EXTERNAL_CLIENT && owner_ip != 0 &&
                         caddr.sin_addr.s_addr != owner_ip)) {
                    log_client_close(new_fd, slot, client_fds[slot] >= 0 ?
                                     "reject_occupied" : "reject_owner", 0, 0, 0);
                    close(new_fd);
                } else {
                    int nodelay = 1;
                    setsockopt(new_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

                    /* Big send buffer so a momentary client stall can't fill it and
                     * make the MSG_DONTWAIT broadcast() drop a chunk mid-SysEx (which
                     * offsets the rest of a bulk dump).  A full Set List is ~79 KB;
                     * 256 KB gives comfortable margin.  Use SO_SNDBUFFORCE (we run as
                     * root) so the request isn't silently clamped to wmem_max (~106 KB
                     * on this box); fall back to SO_SNDBUF if FORCE is unavailable. */
                    int sndbuf = 256 * 1024;
                    if (setsockopt(new_fd, SOL_SOCKET, SO_SNDBUFFORCE, &sndbuf, sizeof(sndbuf)) != 0)
                        setsockopt(new_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

                    /* Open MIDI injection and reset ring cursor on first client */
                    if (num_clients == 0) {
                        if (midi_fd >= 0) { close(midi_fd); midi_fd = -1; }
                        midi_fd = open("/proc/.midi_in", O_WRONLY);
                        if (midi_fd < 0)
                            fprintf(stderr, "warning: can't open /proc/.midi_in\n");
                        reset_midi_out(&midi_out);
                        parser_init(&parser);
                        midi_source_merge_init(&source_merge);
                        memset(&source_records, 0, sizeof(source_records));
                        discard_after_fault = 0;
                    }

                    client_fds[slot] = new_fd;
                    client_ips[slot] = caddr.sin_addr.s_addr;
                    num_clients++;

                    if (debug)
                        fprintf(stderr, "client[%d] connected (total=%d)\n",
                                slot, num_clients);
                }
            }
        }

        /* Inbound MIDI from any TCP client -> inject into Kronos. */
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (client_fds[i] < 0 || !FD_ISSET(client_fds[i], &rfds)) continue;
            int n = recv(client_fds[i], buf, sizeof(buf), 0);
            if (n < 0 && errno == EINTR)
                continue;   /* signal mid-recv - retry next loop iteration */
            if (n <= 0) {
                close_client(i, n == 0 ? "recv_eof" : "recv_error",
                             sizeof(buf), n, n < 0 ? errno : 0);
                if (num_clients == 0 && midi_fd >= 0) {
                    close(midi_fd);
                    midi_fd = -1;
                }
            } else {
                if (debug) {
                    int j;
                    fprintf(stderr, "TCP[%d]->MIDI %d bytes:", i, n);
                    for (j = 0; j < n && j < 16; j++)
                        fprintf(stderr, " %02x", buf[j]);
                    if (n > 16) fprintf(stderr, " ...");
                    fprintf(stderr, "\n");
                }
                if (midi_fd >= 0) {
                    ssize_t w = write(midi_fd, buf, n);
                    if (w != n) {
                        /* /proc/.midi_in is gone (OA teardown) or short-write -
                         * the drain check above already handles EAGAIN/EWOULDBLOCK,
                         * so a mismatch here is permanent.  Close and stop injecting. */
                        if (debug)
                            fprintf(stderr, "midi_in write(%d) returned %zd, closing\n", n, w);
                        close(midi_fd);
                        midi_fd = -1;
                    }
                }
            }
        }

        /* Outbound MIDI from Kronos -> parse -> broadcast to all clients. */
        if (num_clients > 0 || discard_after_fault) {
            int n = read_midi_out(&midi_out, buf, sizeof(buf));
            int j, capture_fault = 0, capture_error = n < 0 ? errno : 0;
            parser.saw_sysex = 0;
            if (num_clients > 0 && midi_out.tagged) {
                if (n < 0 && errno != EINTR && errno != EAGAIN)
                    capture_fault = 1;
                else if (n > 0 &&
                         midi_source_records_feed(&source_records, &source_merge,
                                                  buf, (size_t)n, parser_emit, &parser) < 0)
                    capture_fault = 1;
            } else if (num_clients > 0) {
                for (j = 0; j < n; j++)
                    parser_feed(&parser, buf[j]);
            } else if (n < 0 && errno == EOVERFLOW) {
                reset_midi_out(&midi_out);
            }
            if (capture_fault) {
                for (j = 0; j < MAX_CLIENTS; j++) {
                    close_client(j, n < 0 ? "capture_read_error" : "capture_framing",
                                 sizeof(buf), n, capture_error);
                }
                num_clients = 0;
                if (midi_fd >= 0) { close(midi_fd); midi_fd = -1; }
                reset_midi_out(&midi_out);
                parser_init(&parser);
                midi_source_merge_init(&source_merge);
                memset(&source_records, 0, sizeof(source_records));
                discard_after_fault = 1;
                fast_polls = 300;
            }
            /* SysEx in this read (or still open across it) = a dump is flowing:
             * stay at 1 ms for ~0.3 s past the last byte so the whole burst drains
             * fast.  Anything else is performance traffic: ~0.3 s at the warm
             * rate.  Then idle-slow. */
            if (n > 0) {
                if (discard_after_fault || parser.saw_sysex || parser.in_sysex)
                    fast_polls = 300;
                else
                    warm_polls = WARM_POLLS;
            }
        }
    }

    for (i = 0; i < MAX_CLIENTS; i++)
        close_client(i, exit_reason, 0, 0, exit_error);
    if (midi_out.ring_fd >= 0) close(midi_out.ring_fd);
    if (midi_fd >= 0) close(midi_fd);
    close(server_fd);
    fprintf(stderr, "midi_tcp: shutdown\n");
    return 0;
}
