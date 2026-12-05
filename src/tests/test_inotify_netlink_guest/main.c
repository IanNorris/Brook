// Guest test for inotify and NETLINK_ROUTE (static musl; also runs on Linux).
//
//   INOTNL.ELF inotify DIR...      create/open/modify/close/attrib/rename/
//                                  mkdir/rmdir/delete/delete-self in each DIR
//                                  (fat:DIR for a FAT directory)
//   INOTNL.ELF bind SRC BIND       watch through a bind mount (private mount
//                                  namespace, needs CAP_SYS_ADMIN)
//   INOTNL.ELF netlink             bind groups, dump links/addresses/routes
//   INOTNL.ELF monitor SECONDS     print RTM_* notifications for SECONDS
//   INOTNL.ELF watch DIR SECONDS   print inotify events on DIR for SECONDS
//
// Prints "INOTNL <section> OK" or "INOTNL <section> FAIL <reason>".
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char* g_section = "?";
static void fail(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    printf("INOTNL %s FAIL ", g_section);
    vprintf(format, args);
    printf(" (errno %d %s)\n", errno, strerror(errno));
    va_end(args);
    fflush(stdout);
    exit(1);
}

// ---------------------------------------------------------------- inotify

struct Expect { int wd; uint32_t mask; const char* name; int seen; };
static uint32_t g_cookie;

// Read everything queued now and match it against expected as a multiset.
static void expect(int fd, const char* step, struct Expect* want, int count)
{
    struct pollfd p = {fd, POLLIN, 0};
    if (count && poll(&p, 1, 2000) != 1) fail("%s: no event within 2 s", step);
    int pending = 0;
    if (count && (ioctl(fd, FIONREAD, &pending) || pending <= 0)) fail("%s: FIONREAD %d", step, pending);
    char buffer[4096] __attribute__((aligned(8)));
    int got = 0, cookieFrom = -1, cookieTo = -1;
    for (;;) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EAGAIN) {
            // Late events from the same operation: allow 100 ms to settle.
            if (got < count && poll(&p, 1, 100) == 1) continue;
            break;
        }
        if (n <= 0) fail("%s: read %zd", step, n);
        for (char* at = buffer; at < buffer + n;) {
            struct inotify_event* event = (struct inotify_event*)at;
            const char* name = event->len ? event->name : "";
            int matched = 0;
            for (int i = 0; i < count && !matched; ++i) {
                if (want[i].seen || want[i].wd != event->wd || want[i].mask != event->mask ||
                    strcmp(want[i].name, name)) continue;
                want[i].seen = matched = 1;
                if (event->mask & IN_MOVED_FROM) cookieFrom = (int)event->cookie;
                if (event->mask & IN_MOVED_TO) cookieTo = (int)event->cookie;
            }
            if (!matched) fail("%s: unexpected wd=%d mask=0x%x name='%s'", step, event->wd, event->mask, name);
            ++got;
            at += sizeof(*event) + event->len;
        }
    }
    for (int i = 0; i < count; ++i)
        if (!want[i].seen) fail("%s: missing wd=%d mask=0x%x name='%s'", step, want[i].wd, want[i].mask, want[i].name);
    if (cookieFrom != cookieTo || (cookieFrom >= 0 && cookieFrom == 0)) fail("%s: move cookies %d/%d", step, cookieFrom, cookieTo);
    if (cookieFrom > 0) g_cookie = (uint32_t)cookieFrom;
    printf("INOTNL %s step %s: %d events\n", g_section, step, got);
}
#define EXPECT(fd, step, ...) do { struct Expect e_[] = {__VA_ARGS__}; expect(fd, step, e_, (int)(sizeof(e_)/sizeof(e_[0]))); } while (0)

static void path(char* out, const char* dir, const char* leaf) { snprintf(out, 512, "%s/%s", dir, leaf); }

// "fat:DIR": FAT object identities follow the directory entry, so a watch
// on a file does not follow it across rename (Linux vfat differs only while
// the inode stays cached). Unix filesystems check the full sequence.
static void inotifySuite(const char* dir)
{
    const int fat = !strncmp(dir, "fat:", 4);
    if (fat) dir += 4;
    char a[512], b[512], c[512], sub[512];
    path(a, dir, "a"); path(b, dir, "b"); path(c, dir, "c"); path(sub, dir, "sub");
    unlink(a); unlink(b); unlink(c); rmdir(sub);
    if (mkdir(dir, 0755) && errno != EEXIST) fail("mkdir %s", dir);
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) fail("inotify_init1");
    if ((fcntl(fd, F_GETFD) & FD_CLOEXEC) == 0 || !(fcntl(fd, F_GETFL) & O_NONBLOCK)) fail("init1 flags");
    const uint32_t all = IN_ALL_EVENTS & ~IN_ACCESS;
    int wd = inotify_add_watch(fd, dir, all | IN_ONLYDIR);
    if (wd <= 0) fail("add_watch %s", dir);
    if (inotify_add_watch(fd, dir, all | IN_MASK_CREATE) != -1 || errno != EEXIST) fail("MASK_CREATE on existing watch");
    if (inotify_add_watch(fd, dir, all) != wd) fail("re-add returned a new wd");

    int f = open(a, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (f < 0) fail("create %s", a);
    EXPECT(fd, "create", {wd, IN_CREATE, "a", 0}, {wd, IN_OPEN, "a", 0});
    if (write(f, "hello\n", 6) != 6) fail("write");
    EXPECT(fd, "modify", {wd, IN_MODIFY, "a", 0});
    close(f);
    EXPECT(fd, "close-write", {wd, IN_CLOSE_WRITE, "a", 0});

    if (inotify_add_watch(fd, a, IN_ATTRIB | IN_ONLYDIR) != -1 || errno != ENOTDIR) fail("ONLYDIR on a file");
    int wf = inotify_add_watch(fd, a, IN_MODIFY | IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF | IN_CLOSE);
    if (wf <= 0 || wf == wd) fail("file watch %d", wf);
    // Brook's FAT root (the QEMU initrd) supports neither chmod nor utimes.
    errno = 0;
    if (chmod(a, 0600) && errno != EOPNOTSUPP && errno != EPERM) fail("chmod");
    if (errno != EOPNOTSUPP && errno != EPERM) EXPECT(fd, "attrib", {wd, IN_ATTRIB, "a", 0}, {wf, IN_ATTRIB, "", 0});
    if (!utimensat(AT_FDCWD, a, NULL, 0)) EXPECT(fd, "utimes", {wd, IN_ATTRIB, "a", 0}, {wf, IN_ATTRIB, "", 0});
    else if (errno != EOPNOTSUPP) fail("utimensat");

    f = open(a, O_RDONLY);
    char byte;
    if (f < 0 || read(f, &byte, 1) != 1) fail("reopen");
    close(f);
    EXPECT(fd, "open-read-close", {wd, IN_OPEN, "a", 0}, {wd, IN_CLOSE_NOWRITE, "a", 0}, {wf, IN_CLOSE_NOWRITE, "", 0});

    if (rename(a, b)) fail("rename");
    EXPECT(fd, "rename", {wd, IN_MOVED_FROM, "a", 0}, {wd, IN_MOVED_TO, "b", 0}, {wf, IN_MOVE_SELF, "", 0});

    if (mkdir(sub, 0755)) fail("mkdir sub");
    EXPECT(fd, "mkdir", {wd, IN_CREATE | IN_ISDIR, "sub", 0});
    if (rmdir(sub)) fail("rmdir");
    EXPECT(fd, "rmdir", {wd, IN_DELETE | IN_ISDIR, "sub", 0});

    if (unlink(b)) fail("unlink");
    if (fat) {
        EXPECT(fd, "unlink", {wd, IN_DELETE, "b", 0});
        inotify_rm_watch(fd, wf);
        EXPECT(fd, "rm-file-watch", {wf, IN_IGNORED, "", 0});
    } else EXPECT(fd, "unlink", {wd, IN_DELETE, "b", 0}, {wf, IN_ATTRIB, "", 0}, {wf, IN_DELETE_SELF, "", 0}, {wf, IN_IGNORED, "", 0});

    // select() and epoll readiness, a blocking reader woken by another task,
    // IN_ONESHOT and rm_watch's IN_IGNORED.
    int blocking = (int)syscall(SYS_inotify_init);
    if (blocking < 0 || fcntl(blocking, F_GETFD) != 0 ||
        fcntl(blocking, F_GETFL) != O_RDONLY) fail("legacy inotify_init flags");
    int wb = inotify_add_watch(blocking, dir, IN_CREATE | IN_ONESHOT);
    if (blocking < 0 || wb <= 0) fail("blocking watch");
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = {.events = EPOLLIN, .data.fd = blocking};
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, blocking, &ev)) fail("epoll_ctl");
    pid_t child = fork();
    if (child == 0) { usleep(200000); int x = open(c, O_CREAT | O_WRONLY, 0644); close(x); _exit(x < 0); }
    struct epoll_event out;
    if (epoll_wait(ep, &out, 1, 3000) != 1 || out.data.fd != blocking) fail("epoll_wait");
    fd_set set; FD_ZERO(&set); FD_SET(blocking, &set);
    struct timeval zero = {0, 0};
    if (select(blocking + 1, &set, NULL, NULL, &zero) != 1) fail("select");
    char buffer[512] __attribute__((aligned(8)));
    ssize_t n = read(blocking, buffer, sizeof(buffer));
    struct inotify_event* event = (struct inotify_event*)buffer;
    if (n < (ssize_t)sizeof(*event) || event->wd != wb || event->mask != IN_CREATE || strcmp(event->name, "c"))
        fail("blocking read %zd", n);
    int status = 0;
    waitpid(child, &status, 0);
    // IN_IGNORED from ONESHOT may already be in this read or the next one.
    if ((size_t)n == sizeof(*event) + event->len) {
        n = read(blocking, buffer, sizeof(buffer));
        if (n != sizeof(*event) || event->mask != IN_IGNORED) fail("oneshot IN_IGNORED");
    }
    char tiny[8];
    int again = inotify_add_watch(blocking, dir, IN_DELETE);
    unlink(c);
    if (poll(&(struct pollfd){blocking, POLLIN, 0}, 1, 2000) != 1) fail("delete poll");
    if (read(blocking, tiny, sizeof(tiny)) != -1 || errno != EINVAL) fail("short read must be EINVAL");
    n = read(blocking, buffer, sizeof(buffer));
    if (n <= 0 || event->wd != again || event->mask != IN_DELETE) fail("delete after short read");
    if (inotify_rm_watch(blocking, again) || inotify_rm_watch(blocking, again) != -1 || errno != EINVAL) fail("rm_watch");
    n = read(blocking, buffer, sizeof(buffer));
    if (n != sizeof(*event) || event->wd != again || event->mask != IN_IGNORED) fail("rm_watch IN_IGNORED");
    close(ep); close(blocking); close(fd);
    printf("INOTNL %s %s OK\n", g_section, dir);
}

static void limits(void)
{
    const char* names[] = {"max_queued_events", "max_user_instances", "max_user_watches"};
    for (int i = 0; i < 3; ++i) {
        char file[128], text[32] = {0};
        snprintf(file, sizeof(file), "/proc/sys/fs/inotify/%s", names[i]);
        int f = open(file, O_RDONLY);
        if (f < 0 || read(f, text, sizeof(text) - 1) <= 0 || atoi(text) <= 0) fail("read %s", file);
        close(f);
        printf("INOTNL inotify %s=%d\n", names[i], atoi(text));
    }
}

// Watch one directory through two paths that name the same inode.
static void bindSuite(const char* source, const char* bound)
{
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    mkdir(source, 0755); mkdir(bound, 0755);
    if (mount(source, bound, NULL, MS_BIND, NULL)) fail("bind %s -> %s", source, bound);
    int fd = inotify_init1(IN_NONBLOCK);
    int viaBind = inotify_add_watch(fd, bound, IN_CREATE | IN_DELETE | IN_CLOSE_WRITE);
    int viaSource = inotify_add_watch(fd, source, IN_CREATE | IN_DELETE | IN_CLOSE_WRITE);
    // One inode, one instance: one watch descriptor whichever path named it.
    if (viaBind <= 0 || viaSource != viaBind) fail("watch ids %d %d", viaBind, viaSource);
    char file[512];
    path(file, source, "x");
    int f = open(file, O_CREAT | O_WRONLY, 0644); write(f, "1", 1); close(f);
    EXPECT(fd, "source-write", {viaBind, IN_CREATE, "x", 0}, {viaBind, IN_CLOSE_WRITE, "x", 0});
    path(file, bound, "x");
    if (unlink(file)) fail("unlink through bind");
    EXPECT(fd, "bind-unlink", {viaBind, IN_DELETE, "x", 0});
    // A second instance watching only the bind path still sees source changes.
    int other = inotify_init1(IN_NONBLOCK);
    int wo = inotify_add_watch(other, bound, IN_CREATE);
    path(file, source, "y");
    f = open(file, O_CREAT | O_WRONLY, 0644); close(f); unlink(file);
    EXPECT(other, "other-instance", {wo, IN_CREATE, "y", 0});
    umount(bound);
    printf("INOTNL bind OK\n");
}

// ---------------------------------------------------------------- netlink

static int g_dumpSequence = 100;
struct Summary { int links, upLinks, loopback, addresses, ethAddresses, routes, defaultRoutes, done; };

static void printLink(struct nlmsghdr* h, struct Summary* s)
{
    struct ifinfomsg* link = NLMSG_DATA(h);
    int n = IFLA_PAYLOAD(h);
    const char* name = "?"; unsigned mtu = 0, oper = 255;
    for (struct rtattr* a = IFLA_RTA(link); RTA_OK(a, n); a = RTA_NEXT(a, n)) {
        if (a->rta_type == IFLA_IFNAME) name = RTA_DATA(a);
        if (a->rta_type == IFLA_MTU) mtu = *(unsigned*)RTA_DATA(a);
        if (a->rta_type == IFLA_OPERSTATE) oper = *(unsigned char*)RTA_DATA(a);
    }
    char byIndex[IF_NAMESIZE] = "";
    if_indextoname((unsigned)link->ifi_index, byIndex);
    printf("INOTNL netlink link %d %s flags=0x%x mtu=%u operstate=%u indextoname=%s\n",
           link->ifi_index, name, link->ifi_flags, mtu, oper, byIndex);
    if (strcmp(byIndex, name)) fail("if_indextoname(%d) %s != %s", link->ifi_index, byIndex, name);
    ++s->links;
    if (link->ifi_flags & IFF_LOOPBACK) ++s->loopback;
    // Chromium's AddressTrackerLinux online test.
    else if ((link->ifi_flags & (IFF_UP | IFF_RUNNING | IFF_LOWER_UP)) == (IFF_UP | IFF_RUNNING | IFF_LOWER_UP)) ++s->upLinks;
}

static void printAddress(struct nlmsghdr* h, struct Summary* s)
{
    struct ifaddrmsg* address = NLMSG_DATA(h);
    int n = IFA_PAYLOAD(h);
    char text[64] = "?", label[IF_NAMESIZE] = "";
    for (struct rtattr* a = IFA_RTA(address); RTA_OK(a, n); a = RTA_NEXT(a, n)) {
        if (a->rta_type == IFA_LOCAL || (a->rta_type == IFA_ADDRESS && !strcmp(text, "?")))
            inet_ntop(address->ifa_family, RTA_DATA(a), text, sizeof(text));
        if (a->rta_type == IFA_LABEL) snprintf(label, sizeof(label), "%s", (char*)RTA_DATA(a));
    }
    printf("INOTNL netlink %s %s %s/%u index=%u\n", h->nlmsg_type == RTM_DELADDR ? "deladdr" : "addr",
           label, text, address->ifa_prefixlen, address->ifa_index);
    ++s->addresses;
    if (strcmp(label, "lo")) ++s->ethAddresses;
}

static void printRoute(struct nlmsghdr* h, struct Summary* s)
{
    struct rtmsg* route = NLMSG_DATA(h);
    int n = RTM_PAYLOAD(h);
    char destination[64] = "default", gateway[64] = "";
    unsigned oif = 0, table = route->rtm_table;
    for (struct rtattr* a = RTM_RTA(route); RTA_OK(a, n); a = RTA_NEXT(a, n)) {
        if (a->rta_type == RTA_DST) inet_ntop(AF_INET, RTA_DATA(a), destination, sizeof(destination));
        if (a->rta_type == RTA_GATEWAY) inet_ntop(AF_INET, RTA_DATA(a), gateway, sizeof(gateway));
        if (a->rta_type == RTA_OIF) oif = *(unsigned*)RTA_DATA(a);
        if (a->rta_type == RTA_TABLE) table = *(unsigned*)RTA_DATA(a);
    }
    printf("INOTNL netlink %s %s/%u via %s oif=%u table=%u type=%u\n", h->nlmsg_type == RTM_DELROUTE ? "delroute" : "route",
           destination, route->rtm_dst_len, gateway[0] ? gateway : "-", oif, table, route->rtm_type);
    ++s->routes;
    if (!route->rtm_dst_len && table == RT_TABLE_MAIN && gateway[0]) ++s->defaultRoutes;
}

// Every receive uses a 4096-byte buffer, as glibc getifaddrs and Chromium do.
static int receive(int fd, struct Summary* s, int sequence, uint32_t port, int flags)
{
    char buffer[4096] __attribute__((aligned(8)));
    struct sockaddr_nl from;
    struct iovec iov = {buffer, sizeof(buffer)};
    struct msghdr message = {.msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &iov, .msg_iovlen = 1};
    ssize_t n = recvmsg(fd, &message, flags);
    if (n < 0) return -errno;
    if (message.msg_flags & MSG_TRUNC) fail("datagram larger than 4096 bytes");
    if (from.nl_family != AF_NETLINK || from.nl_pid) fail("source address %u/%u", from.nl_family, from.nl_pid);
    int last = 0;
    for (struct nlmsghdr* h = (struct nlmsghdr*)buffer; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
        if (sequence && (h->nlmsg_seq != (unsigned)sequence || h->nlmsg_pid != port)) fail("seq/pid %u/%u", h->nlmsg_seq, h->nlmsg_pid);
        if (h->nlmsg_type == NLMSG_DONE) { ++s->done; last = 1; continue; }
        if (h->nlmsg_type == NLMSG_ERROR) return ((struct nlmsgerr*)NLMSG_DATA(h))->error ? ((struct nlmsgerr*)NLMSG_DATA(h))->error : 1;
        if (h->nlmsg_type == RTM_NEWLINK || h->nlmsg_type == RTM_DELLINK) printLink(h, s);
        else if (h->nlmsg_type == RTM_NEWADDR || h->nlmsg_type == RTM_DELADDR) printAddress(h, s);
        else if (h->nlmsg_type == RTM_NEWROUTE || h->nlmsg_type == RTM_DELROUTE) printRoute(h, s);
        else fail("message type %u", h->nlmsg_type);
        if (!sequence) printf("INOTNL monitor groups=0x%x type=%u\n", from.nl_groups, h->nlmsg_type);
    }
    return last ? 2 : 0;
}

// iproute2 sends the full family header (strict checking); Chromium and
// glibc send a bare rtgenmsg. Both must produce the same dump.
static int dump(int fd, uint32_t port, uint16_t type, uint8_t family, struct Summary* s, int fullHeader)
{
    struct { struct nlmsghdr h; union { struct rtgenmsg g; struct ifinfomsg link; struct ifaddrmsg address; struct rtmsg route; } body; } request;
    memset(&request, 0, sizeof(request));
    const unsigned body = !fullHeader ? sizeof(struct rtgenmsg) : type == RTM_GETLINK ? sizeof(struct ifinfomsg) :
                          type == RTM_GETADDR ? sizeof(struct ifaddrmsg) : sizeof(struct rtmsg);
    request.h = (struct nlmsghdr){NLMSG_LENGTH(body), type, NLM_F_REQUEST | NLM_F_DUMP, (unsigned)++g_dumpSequence, 0};
    request.body.g.rtgen_family = family;
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (sendto(fd, &request, request.h.nlmsg_len, 0, (struct sockaddr*)&kernel, sizeof(kernel)) != (ssize_t)request.h.nlmsg_len)
        fail("sendto type %u", type);
    for (int datagrams = 1; ; ++datagrams) {
        int r = receive(fd, s, g_dumpSequence, port, 0);
        if (r == 2) return datagrams;
        if (r) return r;
    }
}

static void netlinkSuite(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) fail("socket");
    struct sockaddr_nl local = {.nl_family = AF_NETLINK,
        .nl_groups = RTMGRP_LINK | RTMGRP_NOTIFY | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR | RTMGRP_IPV4_ROUTE};
    if (bind(fd, (struct sockaddr*)&local, sizeof(local))) fail("bind with route groups");
    socklen_t length = sizeof(local);
    if (getsockname(fd, (struct sockaddr*)&local, &length) || !local.nl_pid) fail("getsockname");
    int one = 1, size = 32768;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) || setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) ||
        setsockopt(fd, SOL_NETLINK, NETLINK_EXT_ACK, &one, sizeof(one)) ||
        setsockopt(fd, SOL_NETLINK, NETLINK_GET_STRICT_CHK, &one, sizeof(one))) fail("iproute2 socket options");
    struct Summary s = {0};
    int r = dump(fd, local.nl_pid, RTM_GETLINK, AF_UNSPEC, &s, 1);
    if (r <= 0 || s.done != 1 || s.loopback != 1 || s.upLinks < 1) fail("links %d (loopback %d, online %d)", r, s.loopback, s.upLinks);
    r = dump(fd, local.nl_pid, RTM_GETADDR, AF_UNSPEC, &s, 1);
    if (r <= 0 || s.ethAddresses < 1) fail("addresses %d (%d)", r, s.ethAddresses);
    const int v4 = s.addresses;
    r = dump(fd, local.nl_pid, RTM_GETADDR, AF_INET, &s, 1);
    if (r <= 0 || s.addresses == v4) fail("AF_INET addresses");
    const int afterInet = s.addresses;
    r = dump(fd, local.nl_pid, RTM_GETADDR, AF_INET6, &s, 1);
    if (r <= 0) fail("AF_INET6 dump");
    printf("INOTNL netlink ipv6 addresses=%d\n", s.addresses - afterInet);
    r = dump(fd, local.nl_pid, RTM_GETROUTE, AF_INET, &s, 1);
    if (r <= 0 || s.defaultRoutes != 1) fail("routes %d (default %d)", r, s.defaultRoutes);
    // Unsupported dumps fail with an errno instead of hanging.
    r = dump(fd, local.nl_pid, RTM_GETNEIGH + 100, AF_UNSPEC, &s, 0);
    if (r != -EOPNOTSUPP) fail("unknown request returned %d", r);
    if (receive(fd, &s, 0, 0, MSG_DONTWAIT) != -EAGAIN) fail("stray datagram");
    close(fd);
    // Chromium's AddressTrackerLinux: bare rtgenmsg requests on a SOCK_RAW
    // socket bound to its groups, without strict checking.
    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    local = (struct sockaddr_nl){.nl_family = AF_NETLINK, .nl_groups = RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR | RTMGRP_NOTIFY | RTMGRP_LINK};
    length = sizeof(local);
    if (fd < 0 || bind(fd, (struct sockaddr*)&local, sizeof(local)) || getsockname(fd, (struct sockaddr*)&local, &length)) fail("chromium-style bind");
    struct Summary c = {0};
    if (dump(fd, local.nl_pid, RTM_GETADDR, AF_UNSPEC, &c, 0) <= 0 || dump(fd, local.nl_pid, RTM_GETLINK, AF_UNSPEC, &c, 0) <= 0 ||
        c.addresses != v4 || c.upLinks != s.upLinks) fail("rtgenmsg dumps %d/%d", c.addresses, c.upLinks);
    close(fd);
    // NETLINK_ADD_MEMBERSHIP on a SOCK_DGRAM socket, as some libraries do.
    fd = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_ROUTE);
    int group = RTNLGRP_IPV4_IFADDR;
    if (fd < 0 || setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &group, sizeof(group))) fail("ADD_MEMBERSHIP");
    close(fd);
    printf("INOTNL netlink OK links=%d addresses=%d routes=%d\n", s.links, s.addresses, s.routes);
}

static void monitorSuite(int seconds)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    struct sockaddr_nl local = {.nl_family = AF_NETLINK,
        .nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR | RTMGRP_IPV4_ROUTE};
    if (fd < 0 || bind(fd, (struct sockaddr*)&local, sizeof(local))) fail("monitor bind");
    printf("INOTNL monitor ready\n");
    fflush(stdout);
    struct Summary s = {0};
    const time_t end = time(NULL) + seconds;
    while (time(NULL) < end) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 500) == 1) {
            int r = receive(fd, &s, 0, 0, 0);
            if (r < 0) printf("INOTNL monitor recv %d\n", r);
            fflush(stdout);
        }
    }
    printf("INOTNL monitor %s links=%d addresses=%d routes=%d\n", s.ethAddresses ? "OK" : "NO-ADDRESS", s.links, s.addresses, s.routes);
}

// Print every event on DIR for SECONDS (diagnostics, e.g. /etc while the
// kernel rewrites resolv.conf after a DHCP lease).
static void watchSuite(const char* dir, int seconds)
{
    int fd = inotify_init1(IN_CLOEXEC);
    int wd = fd < 0 ? -1 : inotify_add_watch(fd, dir, IN_ALL_EVENTS);
    if (wd <= 0) fail("watch %s", dir);
    printf("INOTNL watch %s wd=%d ready\n", dir, wd);
    const time_t end = time(NULL) + seconds;
    char buffer[4096] __attribute__((aligned(8)));
    while (time(NULL) < end) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 500) != 1) continue;
        ssize_t n = read(fd, buffer, sizeof(buffer));
        for (char* at = buffer; n > 0 && at < buffer + n;) {
            struct inotify_event* event = (struct inotify_event*)at;
            printf("INOTNL watch t=%ld wd=%d mask=0x%x cookie=%u name=%s\n", (long)(seconds - (end - time(NULL))),
                   event->wd, event->mask, event->cookie, event->len ? event->name : "");
            at += sizeof(*event) + event->len;
        }
    }
    printf("INOTNL watch done\n");
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "inotify")) {
        g_section = "inotify";
        limits();
        for (int i = 2; i < argc; ++i) inotifySuite(argv[i]);
        printf("INOTNL inotify OK\n");
    } else if (argc == 4 && !strcmp(argv[1], "bind")) {
        g_section = "bind";
        // A private mount namespace from fork-style clone(), as bwrap and
        // pressure-vessel create it; non-root adds an owning user namespace.
        const uid_t uid = getuid(); const gid_t gid = getgid();
        const long flags = CLONE_NEWNS | (uid ? CLONE_NEWUSER : 0) | SIGCHLD;
        pid_t child = (pid_t)syscall(SYS_clone, flags, NULL, NULL, NULL, NULL);
        if (child < 0) fail("clone(CLONE_NEWNS%s)", uid ? "|CLONE_NEWUSER" : "");
        if (child == 0) {
            if (uid) {
                char map[64]; int f;
                if ((f = open("/proc/self/setgroups", O_WRONLY)) >= 0) { write(f, "deny", 4); close(f); }
                snprintf(map, sizeof(map), "0 %u 1", uid);
                if ((f = open("/proc/self/uid_map", O_WRONLY)) < 0 || write(f, map, strlen(map)) < 0) fail("uid_map");
                close(f);
                snprintf(map, sizeof(map), "0 %u 1", gid);
                if ((f = open("/proc/self/gid_map", O_WRONLY)) < 0 || write(f, map, strlen(map)) < 0) fail("gid_map");
                close(f);
            }
            bindSuite(argv[2], argv[3]);
            _exit(0);
        }
        int status = 0;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) fail("bind child status 0x%x", status);
    } else if (argc == 2 && !strcmp(argv[1], "netlink")) {
        g_section = "netlink";
        netlinkSuite();
    } else if (argc == 4 && !strcmp(argv[1], "watch")) {
        g_section = "watch";
        watchSuite(argv[2], atoi(argv[3]));
    } else if (argc == 3 && !strcmp(argv[1], "monitor")) {
        g_section = "monitor";
        monitorSuite(atoi(argv[2]));
    } else {
        fprintf(stderr, "usage: %s inotify DIR... | bind SRC BIND | netlink | monitor SECONDS | watch DIR SECONDS\n", argv[0]);
        return 2;
    }
    return 0;
}
