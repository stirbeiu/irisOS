/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: sdk/libwayland/src/wayland-wire.c
 * Purpose: Wayland binary wire transport over POSIX AF_UNIX + SCM_RIGHTS.
 *
 * Licensing: MIT License. Permissive Zone 1 SDK library.
 */

#include <wayland-wire.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

int wl_wire_send(int fd, uint32_t obj_id, uint16_t opcode,
                 const void* payload, uint16_t payload_len, int opt_fd) {
    if (fd < 0) return -1;
    uint16_t total_len = (uint16_t)(sizeof(wl_wire_hdr_t) + payload_len);
    wl_wire_hdr_t hdr;
    hdr.object_id   = obj_id;
    hdr.size_opcode = wl_wire_pack(total_len, opcode);

    struct iovec iov[2];
    int iovcnt = 1;
    iov[0].iov_base = &hdr;
    iov[0].iov_len  = sizeof(hdr);
    if (payload && payload_len > 0) {
        iov[1].iov_base = (void*)payload;
        iov[1].iov_len  = payload_len;
        iovcnt = 2;
    }

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov    = iov;
    msg.msg_iovlen = iovcnt;

    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cbuf;

    if (opt_fd >= 0) {
        memset(&cbuf, 0, sizeof(cbuf));
        msg.msg_control    = cbuf.buf;
        msg.msg_controllen = sizeof(cbuf.buf);
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type  = SCM_RIGHTS;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &opt_fd, sizeof(int));
    }

    ssize_t n = sendmsg(fd, &msg, 0);
    return (n == (ssize_t)total_len) ? 0 : -1;
}

int wl_wire_recv(int fd, wl_wire_hdr_t* out_hdr,
                 void* payload_buf, uint16_t max_payload, int* out_fd, bool nonblock) {
    if (out_fd) *out_fd = -1;
    if (fd < 0 || !out_hdr) return -1;

    uint8_t raw[sizeof(wl_wire_hdr_t) + WL_WIRE_MAX_PAYLOAD];
    uint16_t cap = (max_payload > WL_WIRE_MAX_PAYLOAD) ? WL_WIRE_MAX_PAYLOAD : max_payload;
    struct iovec iov;
    iov.iov_base = raw;
    iov.iov_len  = sizeof(wl_wire_hdr_t) + cap;

    union {
        char buf[CMSG_SPACE(sizeof(int) * 4)];
        struct cmsghdr align;
    } cbuf;

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov        = &iov;
    msg.msg_iovlen     = 1;
    msg.msg_control    = cbuf.buf;
    msg.msg_controllen = sizeof(cbuf.buf);

    ssize_t n = recvmsg(fd, &msg, nonblock ? MSG_DONTWAIT : 0);
    if (n < 0) {
        extern int* __errno_location(void);
        int err = *__errno_location();
        if (err == EAGAIN || err == EWOULDBLOCK) return 0; /* no message waiting */
        return -1;
    }
    if (n == 0) return -2; /* peer closed */
    if ((size_t)n < sizeof(wl_wire_hdr_t)) return -1;

    memcpy(out_hdr, raw, sizeof(wl_wire_hdr_t));
    uint16_t plen = (uint16_t)((size_t)n - sizeof(wl_wire_hdr_t));
    if (plen > 0 && payload_buf) {
        if (plen > max_payload) plen = max_payload;
        memcpy(payload_buf, raw + sizeof(wl_wire_hdr_t), plen);
    }

    /* Extract first SCM_RIGHTS FD (if requested) and close any extra FDs to prevent leaks */
    bool took_fd = false;
    if (msg.msg_controllen >= sizeof(struct cmsghdr)) {
        for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
             cmsg != NULL;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t data_len = (cmsg->cmsg_len > CMSG_LEN(0)) ? (cmsg->cmsg_len - CMSG_LEN(0)) : 0;
                size_t n_fds = data_len / sizeof(int);
                for (size_t k = 0; k < n_fds; ++k) {
                    int rfd = -1;
                    memcpy(&rfd, CMSG_DATA(cmsg) + k * sizeof(int), sizeof(int));
                    if (rfd < 0) continue;
                    if (!took_fd && out_fd != NULL) {
                        *out_fd = rfd;
                        took_fd = true;
                    } else {
                        close(rfd);
                    }
                }
            }
        }
    }
    return 1;
}

size_t wl_wire_pack_str(void* dst, size_t cap, const char* str) {
    const char* s = str ? str : "";
    uint32_t slen = (uint32_t)strlen(s) + 1u;
    size_t padded = (slen + 3u) & ~3u;
    if (4u + padded > cap) return 0;
    uint8_t* p = (uint8_t*)dst;
    memcpy(p, &slen, 4);
    memset(p + 4, 0, padded);
    memcpy(p + 4, s, slen);
    return 4u + padded;
}

size_t wl_wire_unpack_str(const void* src, size_t len, char* out, size_t out_cap) {
    if (out && out_cap > 0) out[0] = '\0';
    if (!src || len < 4u) return 0;
    uint32_t slen = 0;
    memcpy(&slen, src, 4);
    size_t padded = (slen + 3u) & ~3u;
    if (4u + padded > len) return 0;
    if (out && out_cap > 0 && slen > 0) {
        size_t copy = (slen - 1u < out_cap - 1u) ? (slen - 1u) : (out_cap - 1u);
        memcpy(out, (const uint8_t*)src + 4, copy);
        out[copy] = '\0';
    }
    return 4u + padded;
}
