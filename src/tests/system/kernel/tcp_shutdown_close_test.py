#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the production TCP shutdown close path across:
  1. net_socket.cpp: socket_shutdown_tcp_connections() (filtering, lock order,
     backlog connected_children, dying-socket skip, >64 batch, OOM fallback,
     NULL-guard safety, refcount balance).
  2. socket.cpp: socket_shutdown_connections() (no lazy load when unloaded,
     consumer refcount pinning under sLock, unlock before calling into stack,
     NULL shutdown_connections guard).
  3. shutdown.cpp: system_shutdown() (ordering before sync(), bounded drain
     overlap with sync(), zero drain when no TCP sockets closed, IRQ guard).
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[4])

net_socket_src = (
    root / 'src/add-ons/kernel/network/stack/net_socket.cpp').read_text()
socket_src = (root / 'src/system/kernel/fs/socket.cpp').read_text()
shutdown_src = (root / 'src/system/kernel/shutdown.cpp').read_text()


def extract_function(source, start_marker, body_marker=None):
    index = source.index(body_marker or start_marker)
    start = source.rindex(start_marker, 0, index + 1)
    return source[start:source.index('\n}', index) + 2]


def extract_block(source, start_marker, end_marker):
    start = source.index(start_marker)
    end = source.index(end_marker, start)
    end = source.index('\n}', end) + 2
    return source[start:end]


tcp_shutdown_impl = extract_block(
    net_socket_src,
    'static bool\nis_tcp_socket(',
    'socket_shutdown_tcp_connections()')
socket_interface_impl = extract_block(
    socket_src,
    'static net_stack_interface_module_info* sStackInterface',
    'put_stack_interface_module()')
socket_shutdown_impl = extract_function(
    socket_src,
    'size_t\n',
    'socket_shutdown_connections(')
system_shutdown_impl = extract_function(
    shutdown_src,
    'status_t\n',
    'system_shutdown(bool reboot)')

prelude = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int status_t;
typedef int int32;
typedef unsigned int uint32;
typedef int64_t bigtime_t;
typedef int32 team_id;

#define B_OK 0
#define B_ERROR (-1)
#define B_NO_MEMORY (-2)
#define B_SYSTEM_TEAM 1

#define AF_INET 1
#define AF_INET6 2
#define AF_UNIX 3
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_RAW 3
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17
#define SHUT_RDWR 2

#define KDEBUG 1
#define NET_STACK_INTERFACE_MODULE_NAME "network/stack/kernel_interface/v1"

// Track lock state to enforce lock ordering invariants.
struct mutex {
    const char* name;
    bool locked;
};

struct rw_lock {
    const char* name;
    int readers;
    bool writer;
};
#define RW_LOCK_INITIALIZER(name) { name, 0, false }

struct MutexLocker {
    mutex& fLock;
    bool fLocked;
    MutexLocker(mutex& lock) : fLock(lock), fLocked(true) {
        assert(!fLock.locked);
        fLock.locked = true;
    }
    ~MutexLocker() { Unlock(); }
    void Unlock() {
        if (fLocked) {
            assert(fLock.locked);
            fLock.locked = false;
            fLocked = false;
        }
    }
};

struct ReadLocker {
    rw_lock& fLock;
    bool fLocked;
    ReadLocker(rw_lock& lock) : fLock(lock), fLocked(true) {
        assert(!fLock.writer);
        fLock.readers++;
    }
    ~ReadLocker() { Unlock(); }
    void Unlock() {
        if (fLocked) {
            assert(fLock.readers > 0);
            fLock.readers--;
            fLocked = false;
        }
    }
};

struct WriteLocker {
    rw_lock& fLock;
    bool fLocked;
    WriteLocker(rw_lock& lock) : fLock(lock), fLocked(true) {
        assert(!fLock.writer && fLock.readers == 0);
        fLock.writer = true;
    }
    ~WriteLocker() { Unlock(); }
    void Unlock() {
        if (fLocked) {
            assert(fLock.writer);
            fLock.writer = false;
            fLocked = false;
        }
    }
};

static int32 atomic_add(int32* value, int32 delta)
{
    int32 old = *value;
    *value += delta;
    assert(*value >= 0);
    return old;
}

static int32 atomic_get(int32* value)
{
    return *value;
}

// Controllable malloc for OOM testing.
static bool sFailMalloc = false;
static void* test_malloc(size_t size)
{
    if (sFailMalloc)
        return NULL;
    return ::malloc(size);
}
#define malloc test_malloc

// Minimal DoublyLinkedList compatible with SocketList.
template<typename T>
struct SimpleList {
    T* head = NULL;
    T* tail = NULL;

    struct Iterator {
        T* current;
        T* Next() {
            T* item = current;
            if (current != NULL)
                current = current->next_in_list;
            return item;
        }
    };

    void Add(T* item) {
        item->next_in_list = NULL;
        if (tail == NULL) {
            head = tail = item;
        } else {
            tail->next_in_list = item;
            tail = item;
        }
    }

    void Clear() { head = tail = NULL; }
    Iterator GetIterator() { return Iterator{ head }; }
};

struct net_protocol {};
struct net_protocol_module_info {
    status_t (*shutdown)(net_protocol* protocol, int direction);
};

struct net_socket {
    net_protocol* first_protocol;
    net_protocol_module_info* first_info;
    int family;
    int type;
    int protocol;
};

struct net_socket_private;
typedef SimpleList<net_socket_private> SocketList;

struct net_socket_private : net_socket {
    net_socket_private* next_in_list;
    SocketList connected_children;
    mutex lock;
    bool is_connected;
    bool dying;
    int refcount;
    int shutdown_calls;
    int last_shutdown_dir;
};

static SocketList sSocketList;
static mutex sSocketLock = { "sSocketLock", false };

static bool socket_acquire(net_socket* _socket)
{
    net_socket_private* socket = (net_socket_private*)_socket;
    if (socket->dying)
        return false;
    socket->refcount++;
    return true;
}

static bool socket_release(net_socket* _socket)
{
    net_socket_private* socket = (net_socket_private*)_socket;
    assert(socket->refcount > 0);
    socket->refcount--;
    return socket->refcount == 0;
}

// Forward declarations for socket.cpp & shutdown.cpp tests.
struct module_info {};
struct net_stack_interface_module_info {
    module_info info;
    size_t (*shutdown_connections)();
};

static int sModuleLoads = 0;
static int sModuleUnloads = 0;
static status_t get_module(const char* name, module_info** _module)
{
    (void)name;
    (void)_module;
    sModuleLoads++;
    return B_ERROR;
}

static status_t put_module(const char* name)
{
    (void)name;
    sModuleUnloads++;
    return B_OK;
}

// shutdown.cpp test hooks
static bool gKernelShutdown = false;
static bool sInterruptsEnabled = true;
static bigtime_t sNow = 1000000;
static bigtime_t sSyncDuration = 0;
static bigtime_t sSnoozed = 0;
static int sSyncCalls = 0;
static int sArchShutdownCalls = 0;
static int sKillTeamCalls = 0;
static int sEventOrder = 0;
static int sSocketShutdownOrder = 0;
static int sSyncOrder = 0;
static int sArchShutdownOrder = 0;

struct team_info {
    team_id team;
};

static status_t get_next_team_info(int32* cookie, team_info* info)
{
    if (*cookie == 0) {
        *cookie = 1;
        info->team = B_SYSTEM_TEAM;
        return B_OK;
    }
    if (*cookie == 1) {
        *cookie = 2;
        info->team = 42;
        return B_OK;
    }
    return B_ERROR;
}

static status_t kill_team(team_id team)
{
    assert(team != B_SYSTEM_TEAM);
    sKillTeamCalls++;
    return B_OK;
}

static bool are_interrupts_enabled()
{
    return sInterruptsEnabled;
}

static bigtime_t system_time()
{
    return sNow;
}

static status_t snooze(bigtime_t duration)
{
    assert(duration > 0);
    sSnoozed += duration;
    sNow += duration;
    return B_OK;
}

static void sync()
{
    sSyncCalls++;
    sSyncOrder = ++sEventOrder;
    sNow += sSyncDuration;
}

static status_t arch_cpu_shutdown(bool reboot)
{
    (void)reboot;
    sArchShutdownCalls++;
    sArchShutdownOrder = ++sEventOrder;
    return B_OK;
}

// Declare socket_shutdown_connections() before system_shutdown() uses it.
size_t socket_shutdown_connections();
'''

harness = r'''
// #pragma mark - test harness

static net_socket_private* sCurrentExpectedParent = NULL;

static status_t mock_tcp_shutdown(net_protocol* protocol, int direction)
{
    // Lock ordering invariant: sSocketLock must NEVER be held across shutdown().
    assert(!sSocketLock.locked);
    if (sCurrentExpectedParent != NULL)
        assert(!sCurrentExpectedParent->lock.locked);

    net_socket_private* socket = (net_socket_private*)protocol;
    assert(socket->refcount >= 1);
    socket->shutdown_calls++;
    socket->last_shutdown_dir = direction;
    return B_OK;
}

static net_protocol_module_info sMockTcpOps = { mock_tcp_shutdown };
static net_protocol_module_info sMockNullShutdownOps = { NULL };

static void init_socket(net_socket_private* s, int family, int type,
    int protocol, bool connected, bool dying = false,
    net_protocol_module_info* ops = &sMockTcpOps)
{
    *s = {};
    s->first_protocol = (net_protocol*)s;
    s->first_info = ops;
    s->family = family;
    s->type = type;
    s->protocol = protocol;
    s->lock = { "socket", false };
    s->is_connected = connected;
    s->dying = dying;
    s->refcount = 1;
}

static void test_net_socket_filtering_and_backlog()
{
    sSocketList.Clear();
    sFailMalloc = false;

    net_socket_private tcp4_0, tcp4_p, tcp6_0, tcp6_p;
    net_socket_private udp4, raw4, unix_sock;
    net_socket_private listener, backlog_child1, backlog_child2, dying_tcp;
    net_socket_private null_info, null_proto, null_fn;

    init_socket(&tcp4_0, AF_INET, SOCK_STREAM, 0, true);
    init_socket(&tcp4_p, AF_INET, SOCK_STREAM, IPPROTO_TCP, true);
    init_socket(&tcp6_0, AF_INET6, SOCK_STREAM, 0, true);
    init_socket(&tcp6_p, AF_INET6, SOCK_STREAM, IPPROTO_TCP, true);
    init_socket(&udp4, AF_INET, SOCK_DGRAM, IPPROTO_UDP, true);
    init_socket(&raw4, AF_INET, SOCK_RAW, IPPROTO_TCP, true);
    init_socket(&unix_sock, AF_UNIX, SOCK_STREAM, 0, true);
    init_socket(&listener, AF_INET, SOCK_STREAM, IPPROTO_TCP, false);
    init_socket(&backlog_child1, AF_INET, SOCK_STREAM, IPPROTO_TCP, true);
    init_socket(&backlog_child2, AF_INET, SOCK_STREAM, IPPROTO_TCP, true, true);
    init_socket(&dying_tcp, AF_INET, SOCK_STREAM, IPPROTO_TCP, true, true);
    init_socket(&null_info, AF_INET, SOCK_STREAM, IPPROTO_TCP, true, false, NULL);
    init_socket(&null_proto, AF_INET, SOCK_STREAM, IPPROTO_TCP, true);
    null_proto.first_protocol = NULL;
    init_socket(&null_fn, AF_INET, SOCK_STREAM, IPPROTO_TCP, true, false,
        &sMockNullShutdownOps);

    listener.connected_children.Add(&backlog_child1);
    listener.connected_children.Add(&backlog_child2);
    sCurrentExpectedParent = &listener;

    sSocketList.Add(&tcp4_0);
    sSocketList.Add(&tcp4_p);
    sSocketList.Add(&tcp6_0);
    sSocketList.Add(&tcp6_p);
    sSocketList.Add(&udp4);
    sSocketList.Add(&raw4);
    sSocketList.Add(&unix_sock);
    sSocketList.Add(&listener);
    sSocketList.Add(&dying_tcp);
    sSocketList.Add(&null_info);
    sSocketList.Add(&null_proto);
    sSocketList.Add(&null_fn);

    size_t closed = socket_shutdown_tcp_connections();
    assert(closed == 5);
    assert(tcp4_0.shutdown_calls == 1 && tcp4_0.last_shutdown_dir == SHUT_RDWR);
    assert(tcp4_p.shutdown_calls == 1 && tcp4_p.last_shutdown_dir == SHUT_RDWR);
    assert(tcp6_0.shutdown_calls == 1 && tcp6_0.last_shutdown_dir == SHUT_RDWR);
    assert(tcp6_p.shutdown_calls == 1 && tcp6_p.last_shutdown_dir == SHUT_RDWR);
    assert(backlog_child1.shutdown_calls == 1
        && backlog_child1.last_shutdown_dir == SHUT_RDWR);

    // Non-TCP, listener itself, dying, and NULL-guarded sockets untouched.
    assert(udp4.shutdown_calls == 0);
    assert(raw4.shutdown_calls == 0);
    assert(unix_sock.shutdown_calls == 0);
    assert(listener.shutdown_calls == 0);
    assert(backlog_child2.shutdown_calls == 0);
    assert(dying_tcp.shutdown_calls == 0);

    // Every refcount must be balanced back to 1 and all locks released.
    assert(tcp4_0.refcount == 1 && tcp4_p.refcount == 1);
    assert(tcp6_0.refcount == 1 && tcp6_p.refcount == 1);
    assert(listener.refcount == 1 && backlog_child1.refcount == 1);
    assert(backlog_child2.refcount == 1 && dying_tcp.refcount == 1);
    assert(null_info.refcount == 1 && null_proto.refcount == 1
        && null_fn.refcount == 1);
    assert(!sSocketLock.locked && !listener.lock.locked);
    sCurrentExpectedParent = NULL;
}

static void test_large_batch_and_oom_fallback()
{
    const size_t kCount = 100;
    net_socket_private* sockets = new net_socket_private[kCount];

    // 1. Dynamic allocation path (> 64 sockets) closes all 100.
    sSocketList.Clear();
    sFailMalloc = false;
    for (size_t i = 0; i < kCount; i++) {
        init_socket(&sockets[i], AF_INET, SOCK_STREAM, IPPROTO_TCP, true);
        sSocketList.Add(&sockets[i]);
    }
    size_t closed = socket_shutdown_tcp_connections();
    assert(closed == kCount);
    for (size_t i = 0; i < kCount; i++) {
        assert(sockets[i].shutdown_calls == 1);
        assert(sockets[i].refcount == 1);
    }

    // 2. OOM fallback still closes up to the stack batch (16) without crash.
    sSocketList.Clear();
    sFailMalloc = true;
    for (size_t i = 0; i < kCount; i++) {
        init_socket(&sockets[i], AF_INET, SOCK_STREAM, IPPROTO_TCP, true);
        sSocketList.Add(&sockets[i]);
    }
    closed = socket_shutdown_tcp_connections();
    assert(closed == 16);
    for (size_t i = 0; i < kCount; i++) {
        assert(sockets[i].shutdown_calls == (i < 16 ? 1 : 0));
        assert(sockets[i].refcount == 1);
    }

    sFailMalloc = false;
    delete[] sockets;
}

static size_t sStackShutdownReturn = 0;
static int sStackShutdownCalls = 0;
static size_t mock_stack_shutdown_connections()
{
    // sLock must NOT be held while calling into the network stack.
    assert(sLock.readers == 0 && !sLock.writer);
    // Consumer refcount must be pinned so module cannot be unloaded mid-call.
    assert(sStackInterfaceConsumers >= 1);
    sStackShutdownCalls++;
    sSocketShutdownOrder = ++sEventOrder;
    return sStackShutdownReturn;
}

static void test_socket_shutdown_connections_module_safety()
{
    // Case 1: stack not loaded -> returns 0 and never calls get_module().
    sStackInterface = NULL;
    sStackInterfaceConsumers = 0;
    sModuleLoads = 0;
    sModuleUnloads = 0;
    assert(socket_shutdown_connections() == 0);
    assert(sModuleLoads == 0 && sModuleUnloads == 0);
    assert(sStackInterfaceConsumers == 0);

    // Case 2: stack loaded with NULL callback -> returns 0 safely.
    net_stack_interface_module_info nullMod = { {}, NULL };
    sStackInterface = &nullMod;
    sStackInterfaceConsumers = 1; // pretend an active FD holds a ref
    assert(socket_shutdown_connections() == 0);
    assert(sStackInterfaceConsumers == 1);
    assert(sModuleUnloads == 0);

    // Case 3: stack loaded with valid callback -> calls it with sLock unlocked
    // and consumer count pinned, then releases its temporary ref.
    net_stack_interface_module_info validMod = {
        {}, mock_stack_shutdown_connections
    };
    sStackInterface = &validMod;
    sStackInterfaceConsumers = 1;
    sStackShutdownReturn = 3;
    sStackShutdownCalls = 0;
    assert(socket_shutdown_connections() == 3);
    assert(sStackShutdownCalls == 1);
    assert(sStackInterfaceConsumers == 1);
    assert(sLock.readers == 0 && !sLock.writer);
}

static void reset_shutdown_state()
{
    gKernelShutdown = false;
    sInterruptsEnabled = true;
    sNow = 1000000;
    sSyncDuration = 0;
    sSnoozed = 0;
    sSyncCalls = 0;
    sArchShutdownCalls = 0;
    sKillTeamCalls = 0;
    sEventOrder = 0;
    sSocketShutdownOrder = 0;
    sSyncOrder = 0;
    sArchShutdownOrder = 0;
    sStackShutdownCalls = 0;
}

static void test_system_shutdown_ordering_and_drain()
{
    net_stack_interface_module_info validMod = {
        {}, mock_stack_shutdown_connections
    };
    sStackInterface = &validMod;
    sStackInterfaceConsumers = 1;

    // Case 1: 0 TCP sockets closed -> no snooze, still calls sync + arch.
    reset_shutdown_state();
    sStackShutdownReturn = 0;
    assert(system_shutdown(false) == B_OK);
    assert(gKernelShutdown);
    assert(sStackShutdownCalls == 1);
    assert(sSocketShutdownOrder < sSyncOrder);
    assert(sSyncOrder < sArchShutdownOrder);
    assert(sSnoozed == 0);

    // Case 2: 2 TCP sockets closed, fast sync (50ms) -> snoozes remaining 150ms.
    reset_shutdown_state();
    sStackShutdownReturn = 2;
    sSyncDuration = 50000;
    assert(system_shutdown(true) == B_OK);
    assert(sKillTeamCalls == 1);
    assert(sSocketShutdownOrder < sSyncOrder);
    assert(sSyncOrder < sArchShutdownOrder);
    assert(sSnoozed == 150000);

    // Case 3: 2 TCP sockets closed, slow sync (300ms) -> 0ms extra snooze.
    reset_shutdown_state();
    sStackShutdownReturn = 2;
    sSyncDuration = 300000;
    assert(system_shutdown(false) == B_OK);
    assert(sSnoozed == 0);

    // Case 4: interrupts disabled -> skips socket shutdown and snooze.
    reset_shutdown_state();
    sInterruptsEnabled = false;
    sStackShutdownReturn = 5;
    assert(system_shutdown(false) == B_OK);
    assert(sStackShutdownCalls == 0);
    assert(sSnoozed == 0);
    assert(sSyncCalls == 1 && sArchShutdownCalls == 1);
}

int main()
{
    (void)&get_stack_interface_module;
    test_net_socket_filtering_and_backlog();
    test_large_batch_and_oom_fallback();
    test_socket_shutdown_connections_module_safety();
    test_system_shutdown_ordering_and_drain();
    printf("tcp_shutdown_close_test: all assertions passed\n");
    return 0;
}
'''

program = '\n'.join([
    prelude,
    tcp_shutdown_impl,
    socket_interface_impl,
    socket_shutdown_impl,
    system_shutdown_impl,
    harness,
])

with tempfile.TemporaryDirectory() as tmp:
    src_path = Path(tmp) / 'test.cpp'
    bin_path = Path(tmp) / 'test'
    src_path.write_text(program)
    subprocess.run(
        ['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
         '-fsanitize=address,undefined', str(src_path), '-o', str(bin_path)],
        check=True)
    subprocess.run([str(bin_path)], check=True)
