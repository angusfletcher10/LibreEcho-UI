#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "backend_internal.h"
#include "adapter/adapter.h"
#include "json.h"
#include "adapter/wake_health.h"
#include "log.h"
#include "version.h"
#include "factory_reset.h"
#include "service_env.h"
#include "owner_eq.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <ctype.h>
#include <limits.h>
#include <time.h>
#include <sys/utsname.h>

struct linux_state {
    char config[384];
    char temp_path[256];
    unsigned long long cpu_prev_total[LE_MAX_CPUS];
    unsigned long long cpu_prev_busy[LE_MAX_CPUS];
    unsigned char cpu_prev_valid[LE_MAX_CPUS];
};

static struct linux_state *state(struct le_backend *b)
{
    return (struct linux_state *)b->data;
}

static void copy_string(char *dst, size_t dst_size, const char *src)
{
    size_t n;

    if (!dst_size)
        return;
    if (!src)
        src = "";
    n = strlen(src);
    if (n >= dst_size)
        n = dst_size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void read_hostname(char *out, size_t out_size)
{
    if (!out_size)
        return;
    out[0] = '\0';
    if (gethostname(out, out_size - 1) != 0 ||
        !out[0] || !strcmp(out, "(none)"))
        copy_string(out, out_size, "libreecho");
}

static int read_line(const char *path, char *out, size_t out_size)
{
    FILE *f;
    size_t n;

    if (!out || out_size < 2)
        return -1;
    out[0] = '\0';
    f = fopen(path, "r");
    if (!f)
        return -1;
    if (!fgets(out, (int)out_size, f)) {
        fclose(f);
        out[0] = '\0';
        return -1;
    }
    fclose(f);
    n = strcspn(out, "\r\n");
    out[n] = '\0';
    return 0;
}

/*
 * idme lives in one of two places depending on the image: a /proc entry on
 * some builds, and the device tree on this hardware. api.c already accepts
 * either when deciding whether this is real hardware, but the serial read
 * only ever tried /proc -- so on this device it failed and the serial fell
 * back to a hash of the boot id, reported as "device-<hex>". Try both.
 */
static int read_idme_field(const char *field, char *out, size_t out_size)
{
    char path[256];

    snprintf(path, sizeof(path), "/proc/idme/%s", field);
    if (read_line(path, out, out_size) == 0 && out[0])
        return 0;
    snprintf(path, sizeof(path),
             "/sys/firmware/devicetree/base/idme/%s/value", field);
    if (read_line(path, out, out_size) == 0 && out[0])
        return 0;
    out[0] = '\0';
    return -1;
}

static int read_device_serial(char *out, size_t out_size)
{
    const char *idme_path = getenv("LIBREECHO_IDME_SERIAL_PATH");
    size_t i;

    if (idme_path && idme_path[0]) {
        if (read_line(idme_path, out, out_size) != 0 || !out[0])
            return -1;
    } else if (read_idme_field("serial", out, out_size) != 0) {
        return -1;
    }
    for (i = 0; out[i]; ++i)
        if (!isalnum((unsigned char)out[i])) {
            out[0] = '\0';
            return -1;
        }
    return i >= 4 ? 0 : -1;
}

/*
 * The factory MAC lives in idme, but the field name varies between images and
 * this one is not documented anywhere we control, so try the known spellings
 * rather than hard-coding a guess that would silently read nothing. Anything
 * that parses as six hex octets wins; the caller reports which name supplied
 * it so a future image can be matched against the list.
 *
 * Nothing applies this yet -- it is reported so the value can be seen before
 * anything depends on it.
 */
static int mac_text_valid(const char *s)
{
    int digits = 0, seps = 0;
    size_t i;

    for (i = 0; s[i]; ++i) {
        if (isxdigit((unsigned char)s[i])) digits++;
        else if (s[i] == ':' || s[i] == '-') seps++;
        else return 0;
    }
    return digits == 12 && (seps == 0 || seps == 5);
}

static int read_idme_mac(const char *const *fields, size_t field_count,
                         char *out, size_t out_size, char *source,
                         size_t source_size)
{
    char raw[64];
    size_t f, i, n = 0;

    if (source && source_size) source[0] = '\0';
    for (f = 0; f < field_count; ++f) {
        if (read_idme_field(fields[f], raw, sizeof(raw)) != 0)
            continue;
        if (!mac_text_valid(raw))
            continue;
        /* normalise to lower-case colon-separated form */
        for (i = 0; raw[i] && n + 3 < out_size; ++i) {
            if (!isxdigit((unsigned char)raw[i]))
                continue;
            if (n && n % 3 == 2) out[n++] = ':';
            out[n++] = (char)tolower((unsigned char)raw[i]);
        }
        out[n] = '\0';
        if (source && source_size)
            snprintf(source, source_size, "idme/%s", fields[f]);
        return 0;
    }
    out[0] = '\0';
    return -1;
}

static int read_device_mac(char *out, size_t out_size, char *source,
                           size_t source_size)
{
    static const char *const fields[] = { "mac_addr", "macaddr", "wifi_mac",
                                          "wifi_mac_addr", "mac" };
    return read_idme_mac(fields, sizeof(fields) / sizeof(fields[0]),
                         out, out_size, source, source_size);
}

static int read_bt_factory_mac(char *out, size_t out_size)
{
    static const char *const fields[] = { "bt_mac_addr", "bt_mac", "btmac" };
    return read_idme_mac(fields, sizeof(fields) / sizeof(fields[0]),
                         out, out_size, NULL, 0);
}

/* The address the interface is actually using, which is what differs from the
   board's when the driver has generated one. */
static int read_live_mac(const char *path, char *out, size_t out_size)
{
    size_t i;

    if (read_line(path, out, out_size) != 0 || !out[0])
        return -1;
    for (i = 0; out[i]; ++i)
        out[i] = (char)tolower((unsigned char)out[i]);
    return mac_text_valid(out) ? 0 : -1;
}

static int read_redacted_boot_id(char *out, size_t out_size)
{
    const char *cmdline_path = getenv("LIBREECHO_CMDLINE_PATH");
    char cmdline[4096], serial[128];
    const char *key = "androidboot.serialno=";
    const char *start;
    size_t i;
    unsigned long long hash = 1469598103934665603ULL;

    if (!cmdline_path || !cmdline_path[0])
        cmdline_path = "/proc/cmdline";
    if (read_line(cmdline_path, cmdline, sizeof(cmdline)) != 0)
        return -1;
    start = strstr(cmdline, key);
    if (!start)
        return -1;
    start += strlen(key);
    for (i = 0; start[i] && start[i] != ' ' && i + 1 < sizeof(serial); ++i) {
        if (!isalnum((unsigned char)start[i]))
            return -1;
        serial[i] = start[i];
    }
    if (i < 4 || (start[i] != ' ' && start[i] != '\0'))
        return -1;
    serial[i] = '\0';
    for (i = 0; serial[i]; ++i) {
        hash ^= (unsigned char)serial[i];
        hash *= 1099511628211ULL;
    }
    if (snprintf(out, out_size, "device-%016llx", hash) >= (int)out_size)
        return -1;
    return 0;
}

static int parse_cpu_mask(const char *text, int *online, size_t count)
{
    const char *p = text;
    int found = 0;

    while (p && *p) {
        char *end;
        unsigned long first = strtoul(p, &end, 10);
        unsigned long last = first;
        if (end == p)
            break;
        if (*end == '-') {
            p = end + 1;
            last = strtoul(p, &end, 10);
            if (end == p)
                break;
        }
        if (first < count) {
            unsigned long stop = last < count ? last : count - 1;
            unsigned long cpu;
            for (cpu = first; cpu <= stop; ++cpu)
                online[cpu] = 1;
            found = 1;
        }
        p = (*end == ',') ? end + 1 : end;
    }
    return found;
}

static void read_cpu_status(struct le_backend *b, struct le_system_status *o)
{
    FILE *f;
    char line[256], mask[128];
    long configured;
    size_t count, i;
    const char *sysfs_root = getenv("LIBREECHO_CPU_SYSFS_ROOT");

    if (!sysfs_root || !sysfs_root[0])
        sysfs_root = "/sys/devices/system/cpu";
    configured = sysconf(_SC_NPROCESSORS_CONF);
    if (configured < 1)
        configured = 1;
    count = (size_t)configured;
    if (count > LE_MAX_CPUS)
        count = LE_MAX_CPUS;
    o->cpu_count = count;

    for (i = 0; i < count; ++i) {
        char path[PATH_MAX], online[8], frequency[32];
        o->cpus[i].online = 0;
        frequency[0] = '\0';
        snprintf(path, sizeof(path), "%s/cpu%zu/online", sysfs_root, i);
        if (!read_line(path, online, sizeof(online)))
            o->cpus[i].online = atoi(online) != 0;
        snprintf(path, sizeof(path), "%s/cpu%zu/cpufreq/scaling_cur_freq", sysfs_root, i);
        if (read_line(path, frequency, sizeof(frequency))) {
            snprintf(path, sizeof(path), "%s/cpu%zu/cpufreq/cpuinfo_cur_freq", sysfs_root, i);
            (void)read_line(path, frequency, sizeof(frequency));
        }
        o->cpus[i].frequency_khz = atoi(frequency);
    }

    snprintf(line, sizeof(line), "%s/online", sysfs_root);
    if (read_line(line, mask, sizeof(mask)) == 0) {
        int aggregate[LE_MAX_CPUS] = {0};
        if (parse_cpu_mask(mask, aggregate, count)) {
            for (i = 0; i < count; ++i)
                o->cpus[i].online = aggregate[i];
        }
    }

    f = fopen("/proc/stat", "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        unsigned int cpu;
        unsigned long long user, nice, system, idle, iowait;
        unsigned long long irq, softirq, steal;
        unsigned long long busy, total;
        unsigned long long delta_busy, delta_total;

        if (sscanf(line, "cpu%u %llu %llu %llu %llu %llu %llu %llu %llu",
                   &cpu, &user, &nice, &system, &idle, &iowait, &irq,
                   &softirq, &steal) != 9 || cpu >= count)
            continue;
        busy = user + nice + system + irq + softirq + steal;
        total = busy + idle + iowait;
        if (state(b)->cpu_prev_valid[cpu] &&
            total >= state(b)->cpu_prev_total[cpu] &&
            busy >= state(b)->cpu_prev_busy[cpu]) {
            delta_total = total - state(b)->cpu_prev_total[cpu];
            delta_busy = busy - state(b)->cpu_prev_busy[cpu];
            if (delta_total)
                o->cpus[cpu].utilization = (int)((delta_busy * 100) /
                                                 delta_total);
            if (o->cpus[cpu].utilization > 100)
                o->cpus[cpu].utilization = 100;
        }
        state(b)->cpu_prev_total[cpu] = total;
        state(b)->cpu_prev_busy[cpu] = busy;
        state(b)->cpu_prev_valid[cpu] = 1;
    }
    fclose(f);

    {
        int total_utilization = 0;
        int online_count = 0;
        for (i = 0; i < count; ++i) {
            if (!o->cpus[i].online)
                continue;
            total_utilization += o->cpus[i].utilization;
            ++online_count;
        }
        if (online_count)
            o->cpu = total_utilization / online_count;
    }
}

/* Return the first balanced JSON object associated with key. */
static int json_object(const char *json, const char *key,
                       char *out, size_t out_size)
{
    char needle[96];
    const char *p;
    const char *start;
    size_t i, n;
    int depth = 0;
    int string = 0;
    int escaped = 0;

    if (!json || !key || !out || !out_size)
        return 0;
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >=
        (int)sizeof(needle))
        return 0;
    p = strstr(json, needle);
    if (!p)
        return 0;
    p = strchr(p + strlen(needle), '{');
    if (!p)
        return 0;
    start = p;
    for (i = 0; p[i]; ++i) {
        char c = p[i];
        if (string) {
            if (escaped)
                escaped = 0;
            else if (c == '\\')
                escaped = 1;
            else if (c == '"')
                string = 0;
            continue;
        }
        if (c == '"') {
            string = 1;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}' && depth > 0) {
            --depth;
            if (!depth) {
                n = (size_t)(p + i - start + 1);
                if (n >= out_size)
                    return 0;
                memcpy(out, start, n);
                out[n] = '\0';
                return 1;
            }
        }
    }
    return 0;
}

static int json_container(const char *start, char open, char close,
                          char *out, size_t out_size)
{
    size_t i, n;
    int depth = 0;
    int string = 0;
    int escaped = 0;

    if (!start || *start != open || !out || !out_size)
        return 0;
    for (i = 0; start[i]; ++i) {
        char c = start[i];
        if (string) {
            if (escaped)
                escaped = 0;
            else if (c == '\\')
                escaped = 1;
            else if (c == '"')
                string = 0;
            continue;
        }
        if (c == '"') {
            string = 1;
        } else if (c == open) {
            ++depth;
        } else if (c == close && depth > 0) {
            --depth;
            if (!depth) {
                n = i + 1;
                if (n >= out_size)
                    return 0;
                memcpy(out, start, n);
                out[n] = '\0';
                return 1;
            }
        }
    }
    return 0;
}

#ifndef LE_BACKEND_LINUX_TESTING
static int adapter_result(int rc)
{
    if (rc == LE_ADAPTER_OK)
        return LE_OK;
    if (rc == LE_ADAPTER_ERR_CONNECT)
        return LE_NOT_SUPPORTED;
    return LE_IO;
}
#endif

/* A missing companion daemon is a normal condition during early bring-up. */
#ifdef LE_BACKEND_LINUX_TESTING
extern int le_backend_linux_test_adapter_command(const char *, const char *,
                                                  const char *, char *, size_t);
#endif
static int adapter_command_timeout(const char *socket_path, const char *command,
                                   const char *args, char *response,
                                   size_t response_size, int io_timeout_ms)
{
#ifdef LE_BACKEND_LINUX_TESTING
    (void)io_timeout_ms;
    return le_backend_linux_test_adapter_command(socket_path, command, args,
                                                 response, response_size);
#else
    struct le_adapter *adapter;
    int rc;
    int result;

    if (response && response_size)
        response[0] = '\0';
    adapter = le_adapter_connect(socket_path, 100);
    if (!adapter) {
        if (errno == ENOENT || errno == ECONNREFUSED) {
            le_log_debug("backend: adapter %s unavailable (daemon not running?)", command);
            return LE_NOT_SUPPORTED;
        }
        le_log_debug("backend: adapter %s connection failed (errno=%d)", command, errno);
        return LE_IO;
    }
    if (io_timeout_ms > 0)
        le_adapter_set_io_timeout(adapter, io_timeout_ms);
    rc = le_adapter_call(adapter, command, args, response, response_size);
    le_adapter_close(adapter);
    if (rc == LE_ADAPTER_ERR_REJECTED && command && response &&
        !strcmp(command, "cancel") && !strcmp(response, "no such timer"))
        return LE_INVALID;
    if (rc == LE_ADAPTER_ERR_REJECTED && command && response &&
        !strcmp(command, "add") && !strcmp(response, "no free timer slots"))
        return LE_BUSY;
    /* Alarms: a full schedule and an unset clock are both "not now" (409),
       and an instant already past is the caller's mistake (400). */
    if (rc == LE_ADAPTER_ERR_REJECTED && command && response &&
        !strcmp(command, "add_alarm")) {
        if (!strcmp(response, "no free timer slots") ||
            !strcmp(response, "clock not synchronised yet"))
            return LE_BUSY;
        if (!strcmp(response, "time out of range"))
            return LE_INVALID;
    }
    /*
     * The recovery secret commands carry a semantic refusal from networkd --
     * "recovery password is unavailable in this mode" while the captive AP
     * serves, or "recovery-disabled" -- which the API reports as 409 with its
     * own "unavailable in this mode" message. adapter_result() collapses the
     * daemon's ok:false into LE_IO, so on a real backend that refusal surfaced
     * as 503/io_error and the API's 409 branch was unreachable (the mock
     * backend already answers 409). Scoped to the secret commands on purpose:
     * a recovery_configure rejection may be a persist failure, which really is
     * a server-side condition and must stay 503.
     */
    if (rc == LE_ADAPTER_ERR_REJECTED && command &&
        (!strcmp(command, "recovery_prepare") ||
         !strcmp(command, "recovery_psk")))
        return LE_INVALID;
    result = adapter_result(rc);
    if (result != LE_OK)
        le_log_debug("backend: adapter %s failed (rc=%d)", command, rc);
    return result;
#endif
}

static int adapter_command(const char *socket_path, const char *command,
                           const char *args, char *response, size_t response_size)
{
    return adapter_command_timeout(socket_path, command, args, response,
                                   response_size, 0);
}

#ifdef LE_BACKEND_LINUX_TESTING
extern int le_backend_linux_test_adapter_json_command(const char *socket_path,
                                                       const char *command,
                                                       const char *args);
extern int le_backend_linux_test_adapter_json_command_timeout(
    const char *socket_path, const char *command, const char *args,
    int timeout_ms);
static int adapter_json_command(const char *socket_path, const char *command,
                                const char *args)
{
    return le_backend_linux_test_adapter_json_command(socket_path, command, args);
}
static int adapter_json_command_timeout(const char *socket_path,
                                        const char *command, const char *args,
                                        int timeout_ms)
{
    return le_backend_linux_test_adapter_json_command_timeout(
        socket_path, command, args, timeout_ms);
}
#else
static int adapter_json_command(const char *socket_path, const char *command,
                                const char *args)
{
    return adapter_command(socket_path, command, args, NULL, 0);
}
static int adapter_json_command_timeout(const char *socket_path,
                                        const char *command, const char *args,
                                        int timeout_ms)
{
    return adapter_command_timeout(socket_path, command, args, NULL, 0,
                                   timeout_ms);
}
#endif

static int read_wireless_signal(const char *iface)
{
    FILE *f;
    char line[256];
    char name[IFNAMSIZ];
    unsigned int status_word;
    double level;
    int signal;

    f = fopen("/proc/net/wireless", "r");
    if (!f)
        return 0;
    while (fgets(line, sizeof(line), f)) {
        memset(name, 0, sizeof(name));
        if (sscanf(line, " %15[^:]: %x %lf", name, &status_word, &level) != 3)
            continue;
        if (strcmp(name, iface))
            continue;
        (void)status_word;
        if (level <= 0.0)
            signal = (int)((level + 100.0) * 2.0);
        else
            signal = (int)((level * 100.0) / 70.0);
        if (signal < 0)
            signal = 0;
        if (signal > 100)
            signal = 100;
        fclose(f);
        return signal;
    }
    fclose(f);
    return 0;
}

static int read_gateway(const char *iface, char *out, size_t out_size)
{
    FILE *f;
    char line[256], name[IFNAMSIZ];
    unsigned long destination, gateway;
    unsigned int flags;
    struct in_addr addr;

    f = fopen("/proc/net/route", "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, " %15s %lx %lx %x", name, &destination,
                   &gateway, &flags) != 4)
            continue;
        if (destination != 0 || !(flags & 0x2) ||
            (iface && iface[0] && strcmp(iface, name)))
            continue;
        /* /proc/net/route prints IPv4 words in host byte order. */
        addr.s_addr = (uint32_t)gateway;
        if (!inet_ntop(AF_INET, &addr, out, out_size)) {
            fclose(f);
            return -1;
        }
        fclose(f);
        return 0;
    }
    fclose(f);
    return -1;
}

static int read_ip_address(const char *iface, char *out, size_t out_size)
{
    struct ifaddrs *all = NULL;
    struct ifaddrs *it;
    char fallback[INET6_ADDRSTRLEN];

    out[0] = '\0';
    fallback[0] = '\0';
    if (getifaddrs(&all) < 0)
        return -1;
    for (it = all; it; it = it->ifa_next) {
        void *address;
        int family;
        if (!it->ifa_addr || !iface || strcmp(it->ifa_name, iface))
            continue;
        family = it->ifa_addr->sa_family;
        if (family == AF_INET) {
            address = &((struct sockaddr_in *)it->ifa_addr)->sin_addr;
            if (inet_ntop(AF_INET, address, out, out_size)) {
                freeifaddrs(all);
                return 0;
            }
        } else if (family == AF_INET6 && !fallback[0]) {
            address = &((struct sockaddr_in6 *)it->ifa_addr)->sin6_addr;
            if (!inet_ntop(AF_INET6, address, fallback, sizeof(fallback)))
                fallback[0] = '\0';
        }
    }
    if (fallback[0])
        copy_string(out, out_size, fallback);
    freeifaddrs(all);
    return out[0] ? 0 : -1;
}

static void read_dns(char *out, size_t out_size)
{
    FILE *f;
    char line[256], server[128];
    size_t used = 0;

    out[0] = '\0';
    f = fopen("/etc/resolv.conf", "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, " nameserver %127s", server) != 1)
            continue;
        server[strcspn(server, "\r\n")] = '\0';
        if (!server[0])
            continue;
        if (used && used + 1 < out_size)
            out[used++] = ',';
        if (used >= out_size)
            break;
        if (strlen(server) >= out_size - used)
            break;
        strcpy(out + used, server);
        used += strlen(server);
    }
    fclose(f);
}

/*
 * Rank a thermal zone by how well its type identifies it as the SoC.
 *
 * This used to return the first zone whose type contained any of "cpu", "soc",
 * "mtk" or "thermal", which made the answer depend on probe order rather than
 * on intent. On radar_puffin the three board thermistors register as
 * "mtkts_bts0".."mtkts_bts2" and match on "mtk" just as readily as the SoC's
 * own "cpu-thermal" zone does; the right zone wins today only because the
 * device-tree zone happens to register first.
 *
 * Scoring every zone and taking the best removes the ordering dependency, and
 * ranking the board thermistors below the SoC means that if the SoC zone ever
 * disappears we report a real temperature from the wrong place rather than
 * silently swapping one for the other.
 */
#ifndef LE_THERMAL_SYSFS_ROOT
#define LE_THERMAL_SYSFS_ROOT "/sys/class/thermal"
#endif

static int thermal_zone_rank(const char *type)
{
    if (strstr(type, "cpu") || strstr(type, "soc"))
        return 3;
    if (strstr(type, "mtkts"))      /* board thermistors: real, but not the SoC */
        return 1;
    if (strstr(type, "mtk") || strstr(type, "thermal"))
        return 2;
    return 0;
}

/* Ambient light from the vendor TSL2540 sysfs driver. */
#ifndef LE_LIGHT_SYSFS_ROOT
#define LE_LIGHT_SYSFS_ROOT "/sys/bus/i2c/devices"
#endif

static int read_light_level(void)
{
    static const char *const paths[] = {
        LE_LIGHT_SYSFS_ROOT "/0-0039/als_lux",
        LE_LIGHT_SYSFS_ROOT "/1-0039/als_lux",
    };
    char raw[32];
    size_t i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        long value;
        char *end;

        if (read_line(paths[i], raw, sizeof(raw)))
            continue;
        value = strtol(raw, &end, 10);
        if (end == raw)
            continue;
        if (value < 0 || value > 1000000)
            return -1;
        return (int)value;
    }
    return -1;
}

static const char *light_sensor_dir(void)
{
    static const char *const dirs[] = {
        LE_LIGHT_SYSFS_ROOT "/0-0039",
        LE_LIGHT_SYSFS_ROOT "/1-0039",
    };
    static const char *found;
    size_t i;

    /*
     * Only a successful discovery is cached: the TSL2540 driver can create
     * its sysfs node after the first probe, and a cached miss would keep
     * /light reporting the sensor unavailable until the daemon restarted
     * while /status (read_light_level) probes afresh on every call.
     */
    if (found)
        return found;
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        char probe[128];

        snprintf(probe, sizeof(probe), "%s/als_lux", dirs[i]);
        if (access(probe, R_OK) == 0) {
            found = dirs[i];
            break;
        }
    }
    return found;
}

static int light_attr(const char *dir, const char *name, int *out)
{
    char path[160], raw[64], *end;
    long value;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (read_line(path, raw, sizeof(raw)))
        return 0;
    value = strtol(raw, &end, 10);
    if (end == raw)
        return 0;
    *out = (int)value;
    return 1;
}

static int light(struct le_backend *b, struct le_light_state *o)
{
    const char *dir = light_sensor_dir();
    char raw[64];

    (void)b;
    memset(o, 0, sizeof(*o));
    if (!dir)
        return LE_OK;
    o->available = 1;
    snprintf(o->bus, sizeof(o->bus), "i2c %s", strrchr(dir, '/') ? strrchr(dir, '/') + 1 : dir);
    o->lux = -1;
    o->calibrated_lux = -1;
    light_attr(dir, "als_lux", &o->lux);
    light_attr(dir, "als_calibrated_lux", &o->calibrated_lux);
    light_attr(dir, "als_ch0", &o->ch0);
    light_attr(dir, "als_ch1", &o->ch1);
    light_attr(dir, "als_gain", &o->gain);
    light_attr(dir, "als_power_state", &o->powered);
    {
        char path[160];
        snprintf(path, sizeof(path), "%s/als_itime", dir);
        if (!read_line(path, raw, sizeof(raw))) {
            const char *us = strchr(raw, '(');
            if (us)
                o->integration_us = (int)strtol(us + 1, NULL, 10);
        }
        snprintf(path, sizeof(path), "%s/als_auto_gain", dir);
        if (!read_line(path, raw, sizeof(raw)))
            o->auto_gain = strstr(raw, "auto") != NULL;
    }
    return LE_OK;
}

static int read_temperature(void)
{
    char path[PATH_MAX], type_path[PATH_MAX], raw[32], type[64];
    int fallback = 0, best = 0, best_rank = 0;
    unsigned int zone;

    for (zone = 0; zone < 16; ++zone) {
        long value;
        int rank;
        snprintf(path, sizeof(path), "%s/thermal_zone%u/temp",
                 LE_THERMAL_SYSFS_ROOT, zone);
        if (read_line(path, raw, sizeof(raw)))
            continue;
        value = strtol(raw, NULL, 10);
        if (value > 1000)
            value /= 1000;
        if (value < -40 || value > 150)
            continue;
        if (!fallback)
            fallback = (int)value;
        if (value == 0)
            continue;
        snprintf(type_path, sizeof(type_path),
                 "%s/thermal_zone%u/type", LE_THERMAL_SYSFS_ROOT, zone);
        type[0] = '\0';
        (void)read_line(type_path, type, sizeof(type));
        rank = thermal_zone_rank(type);
        if (rank > best_rank) {
            best_rank = rank;
            best = (int)value;
        }
    }
    return best_rank ? best : fallback;
}

static int read_block_capacity_mb(int *megabytes)
{
    FILE *f;
    char line[128];
    unsigned major, minor;
    unsigned long long blocks;
    char name[64];

    if (!megabytes)
        return -1;
    *megabytes = 0;
    f = fopen("/proc/partitions", "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%u %u %llu %63s", &major, &minor, &blocks,
                   name) != 4)
            continue;
        if (!strcmp(name, "mmcblk0") && blocks) {
            *megabytes = (int)((blocks * 1024ULL) / 1048576ULL);
            fclose(f);
            return *megabytes > 0 ? 0 : -1;
        }
    }
    fclose(f);
    return -1;
}

/* status() reads the Linux procfs/sysfs measurements directly. */
static int status(struct le_backend *b, struct le_system_status *o)
{
    FILE *f;
    double up = 0, l1 = 0;
    unsigned long total = 0, avail = 0;
    char key[64], unit[16];
    unsigned long value;
    struct statvfs sv;
    int storage_rc;

    memset(o, 0, sizeof(*o));
    strcpy(o->device_state, "online");
    o->storage = -1;
    o->storage_used_mb = -1;
    o->storage_total_mb = -1;
    strcpy(o->storage_state, "unavailable");
    f = fopen("/proc/uptime", "r");
    if (f) {
        if (fscanf(f, "%lf", &up) == 1)
            o->uptime = up;
        fclose(f);
    }
    f = fopen("/proc/loadavg", "r");
    if (f) {
        if (fscanf(f, "%lf", &l1) == 1)
            o->cpu = (int)(l1 * 25.0);
        fclose(f);
    }
    f = fopen("/proc/meminfo", "r");
    if (f) {
        while (fscanf(f, "%63s %lu %15s", key, &value, unit) == 3) {
            if (!strcmp(key, "MemTotal:"))
                total = value;
            if (!strcmp(key, "MemAvailable:"))
                avail = value;
        }
        fclose(f);
    }
    if (total) {
        o->memory_total_mb = (int)(total / 1024);
        o->memory_used_mb = (int)((total - avail) / 1024);
        o->memory = (int)((total - avail) * 100 / total);
    }
    storage_rc = statvfs("/data", &sv);
    if (storage_rc || !sv.f_blocks || !sv.f_frsize)
        storage_rc = statvfs("/", &sv);
    if (storage_rc || !sv.f_blocks || !sv.f_frsize)
        memset(&sv, 0, sizeof(sv));
    if (sv.f_blocks && sv.f_frsize) {
        unsigned long long t = (unsigned long long)sv.f_blocks * sv.f_frsize;
        unsigned long long u = (unsigned long long)(sv.f_blocks - sv.f_bavail) * sv.f_frsize;
        o->storage_total_mb = (int)(t / 1048576);
        o->storage_used_mb = (int)(u / 1048576);
        o->storage = (int)(u * 100 / t);
        o->storage_available = 1;
        strcpy(o->storage_state, "filesystem");
    } else if (!read_block_capacity_mb(&o->storage_total_mb)) {
        strcpy(o->storage_state, "block-device-unmounted");
    }
    (void)f;
    o->temperature = read_temperature();
    o->light_lux = read_light_level();
    read_cpu_status(b, o);
    return LE_OK;
}

/* device() reports the kernel, host, and immutable IDME board identity. */
/*
 * Real hardware identity, rather than the placeholders this used to report.
 *
 * The device tree carries both the board model and a compatible list whose
 * last entry is the SoC ("mediatek,mt8163"). compatible is a NUL-separated
 * list, not a string, so it is read by length and walked entry by entry.
 */
static int read_dt_string(const char *name, char *out, size_t size)
{
    char path[256];
    FILE *f;
    size_t n;

    if (snprintf(path, sizeof(path),
                 "/sys/firmware/devicetree/base/%s", name) >= (int)sizeof(path))
        return -1;
    f = fopen(path, "rb");
    if (!f)
        return -1;
    n = fread(out, 1, size - 1, f);
    fclose(f);
    if (!n)
        return -1;
    out[n] = '\0';
    return (int)n;
}

static void read_hardware_identity(char *model, size_t model_size,
                                   char *revision, size_t revision_size)
{
    char buffer[256], soc[96];
    int n;

    soc[0] = '\0';
    n = read_dt_string("compatible", buffer, sizeof(buffer));
    if (n > 0) {
        int i = 0;
        /* Walk the NUL-separated entries; the SoC is the last one. */
        while (i < n) {
            size_t len = strlen(buffer + i);
            if (!len)
                break;
            snprintf(soc, sizeof(soc), "%s", buffer + i);
            i += (int)len + 1;
        }
    }
    if (read_dt_string("model", buffer, sizeof(buffer)) > 0 && buffer[0])
        snprintf(model, model_size, "%s", buffer);
    else if (soc[0])
        snprintf(model, model_size, "%s", soc);
    else
        snprintf(model, model_size, "%s", "LibreEcho device");

    if (soc[0]) {
        /* "mediatek,mt8163" reads better as "MediaTek MT8163". */
        char *comma = strchr(soc, ',');
        if (comma) {
            *comma = '\0';
            if (!strcmp(soc, "mediatek"))
                snprintf(revision, revision_size, "MediaTek %s", comma + 1);
            else
                snprintf(revision, revision_size, "%s %s", soc, comma + 1);
        } else {
            snprintf(revision, revision_size, "%s", soc);
        }
    } else {
        snprintf(revision, revision_size, "%s", "unknown");
    }
}

static int device(struct le_backend *b, struct le_device_info *o)
{
    struct utsname u;

    (void)b;
    memset(o, 0, sizeof(*o));
    /* Both boards can report just MT8163 in the device tree. Use the
       image's target_id for display only; unknown images stay generic. */
    {
        char target[64];
        if (read_line("/etc/libreecho/target", target, sizeof(target)) == 0) {
            if (!strcmp(target, "target_id=radar_puffin"))
                copy_string(o->product, sizeof(o->product), "radar");
            else if (!strcmp(target, "target_id=biscuit"))
                copy_string(o->product, sizeof(o->product), "biscuit");
        }
    }
    read_hostname(o->hostname, sizeof(o->hostname));
    copy_string(o->name, sizeof(o->name), "LibreEcho");
    read_hardware_identity(o->model, sizeof(o->model),
                           o->hardware_revision,
                           sizeof(o->hardware_revision));
    if (read_device_serial(o->serial, sizeof(o->serial)) != 0 &&
        read_redacted_boot_id(o->serial, sizeof(o->serial)) != 0)
        strcpy(o->serial, "unavailable");
    (void)read_device_mac(o->factory_mac, sizeof(o->factory_mac),
                          o->mac_source, sizeof(o->mac_source));
    /* os_version is a fixed 32-byte field immediately followed by
       kernel[64]; strcpy of a longer build string silently ran past it
       and corrupted the kernel field. Bound the copy. */
    snprintf(o->os_version, sizeof(o->os_version), "%s",
             LE_OS_VERSION_STRING);
    if (!uname(&u))
        copy_string(o->kernel, sizeof(o->kernel), u.release);
    strcpy(o->backend, "linux");
    return LE_OK;
}

/*
 * Ask networkd for its status. io_timeout_ms bounds the adapter I/O wait; 0
 * keeps the adapter client's default. The static-file path probes the recovery
 * portal on every request through network_portal(), so that one must use a
 * short bound: a stalled networkd (socket accepted, no reply) would otherwise
 * freeze the single event loop for the whole default timeout on every request.
 */
static int networkd_status_timeout(struct le_backend *b,
                                   struct le_network_state *o,
                                   int io_timeout_ms)
{
    char response[LE_ADAPTER_MSG_MAX];
    int found = 0;
    int rc;

    (void)b;
    rc = adapter_command_timeout(LE_ADAPTER_NETWORK_SOCK, "status", NULL,
                                 response, sizeof(response), io_timeout_ms);
    if (rc != LE_OK)
        return rc;

    memset(o, 0, sizeof(*o));
    o->rssi_dbm = -1;
    o->gateway_reachable = -1;
    strcpy(o->recovery_stage, "none");
    read_hostname(o->hostname, sizeof(o->hostname));
    if (json_get_string(response, "state", o->state, sizeof(o->state)) > 0)
        found = 1;
    if (json_get_string(response, "connectivity", o->connectivity,
                        sizeof(o->connectivity)) > 0)
        found = 1;
    (void)json_get_string(response, "recovery_stage", o->recovery_stage,
                          sizeof(o->recovery_stage));
    if (json_get_string(response, "ssid", o->ssid, sizeof(o->ssid)) > 0)
        found = 1;
    (void)json_get_string(response, "ip", o->ip, sizeof(o->ip));
    (void)json_get_string(response, "gateway", o->gateway, sizeof(o->gateway));
    (void)json_get_string(response, "dns", o->dns, sizeof(o->dns));
    (void)json_get_int(response, "signal", &o->signal);
    (void)json_get_int(response, "rssi_dbm", &o->rssi_dbm);
    (void)json_get_bool(response, "gateway_reachable", &o->gateway_reachable);
    (void)json_get_int(response, "liveness_failures", &o->liveness_failures);
    if (!o->connectivity[0]) {
        const char *connectivity = "unknown";
        if (!strcmp(o->state, "disconnected"))
            connectivity = "disconnected";
        else if (o->gateway_reachable > 0)
            connectivity = "healthy";
        else if (o->gateway_reachable == 0)
            connectivity = "degraded";
        copy_string(o->connectivity, sizeof(o->connectivity), connectivity);
    }
    (void)json_get_string(response, "mode", o->mode, sizeof(o->mode));
    if (!o->mode[0])
        copy_string(o->mode, sizeof(o->mode), "client");
    {
        char object[LE_ADAPTER_MSG_MAX];
        if (json_object(response, "recovery", object, sizeof(object))) {
            (void)json_get_string(object, "mode", o->recovery.mode,
                                  sizeof(o->recovery.mode));
            (void)json_get_string(object, "trigger", o->recovery.trigger,
                                  sizeof(o->recovery.trigger));
            (void)json_get_string(object, "ssid", o->recovery.ssid,
                                  sizeof(o->recovery.ssid));
            (void)json_get_string(object, "address", o->recovery.ap_address,
                                  sizeof(o->recovery.ap_address));
            (void)json_get_string(object, "reason", o->recovery.reason,
                                  sizeof(o->recovery.reason));
            (void)json_get_string(object, "error", o->recovery.error,
                                  sizeof(o->recovery.error));
            (void)json_get_string(object, "led_owner", o->recovery.led_owner,
                                  sizeof(o->recovery.led_owner));
            (void)json_get_bool(object, "available", &o->recovery.available);
            (void)json_get_bool(object, "secret_available",
                                &o->recovery.secret_available);
            (void)json_get_bool(object, "enabled", &o->recovery.enabled);
            (void)json_get_bool(object, "net_configured",
                                &o->recovery.net_configured);
            (void)json_get_bool(object, "auto_enabled",
                                &o->recovery.auto_enabled);
            (void)json_get_bool(object, "auto_pending",
                                &o->recovery.auto_pending);
            (void)json_get_int(object, "rate_count",
                               &o->recovery.rate_count);
            (void)json_get_int(object, "children", &o->recovery.children);
            (void)json_get_int64(object, "auto_timeout_ms",
                                 &o->recovery.auto_timeout_ms);
            (void)json_get_int64(object, "auto_countdown_ms",
                                 &o->recovery.auto_countdown_ms);
            /* psk_path is intentionally not copied: it is internal. */
        } else {
            strcpy(o->recovery.mode, "off");
        }
    }
    o->dhcp = o->ip[0] && (!strcmp(o->state, "connected") || o->gateway[0]);
    o->internet = o->gateway[0] && !strcmp(o->state, "connected") &&
                  !strcmp(o->connectivity, "healthy");
    return found ? LE_OK : LE_IO;
}

static int networkd_status(struct le_backend *b, struct le_network_state *o)
{
    return networkd_status_timeout(b, o, 0);
}

/* Bounded recovery-portal probe. 250 ms of adapter I/O on top of the 100 ms
   connect bound keeps a stalled networkd's worst-case cost well under one
   second; the API layer backs off before probing again. */
#define LE_RECOVERY_PORTAL_IO_TIMEOUT_MS 250
static int network_portal(struct le_backend *b, struct le_network_state *o)
{
    return networkd_status_timeout(b, o, LE_RECOVERY_PORTAL_IO_TIMEOUT_MS);
}

/*
 * The board's addresses and the ones actually in use. Reported for both radios
 * so the UI can show them side by side: they differ whenever the driver has
 * generated an address instead of taking the board's, which is why this device
 * lands on a new DHCP lease after most reboots.
 */
static void fill_mac_fields(struct le_network_state *o)
{
    read_device_mac(o->wifi_mac_factory, sizeof(o->wifi_mac_factory), NULL, 0);
    read_bt_factory_mac(o->bt_mac_factory, sizeof(o->bt_mac_factory));
    read_live_mac("/sys/class/net/wlan0/address", o->wifi_mac,
                  sizeof(o->wifi_mac));
    read_live_mac("/sys/class/bluetooth/hci0/address", o->bt_mac,
                  sizeof(o->bt_mac));
}

static int network(struct le_backend *b, struct le_network_state *o)
{
    char path[PATH_MAX];
    char operstate[32];
    char mac[32];
    char iface[IFNAMSIZ];
    int have_iface = 0;

    if (networkd_status(b, o) == LE_OK) {
        fill_mac_fields(o);
        return LE_OK;
    }

    memset(o, 0, sizeof(*o));
    fill_mac_fields(o);
    o->rssi_dbm = -1;
    o->gateway_reachable = -1;
    strcpy(o->recovery_stage, "none");
    strcpy(o->mode, "client");
    strcpy(o->recovery.mode, "off");
    read_hostname(o->hostname, sizeof(o->hostname));

    snprintf(path, sizeof(path), "/sys/class/net/wlan0/operstate");
    if (!read_line(path, operstate, sizeof(operstate))) {
        copy_string(iface, sizeof(iface), "wlan0");
        have_iface = 1;
    } else {
        snprintf(path, sizeof(path), "/sys/class/net/usb0/operstate");
        if (!read_line(path, operstate, sizeof(operstate))) {
            copy_string(iface, sizeof(iface), "usb0");
            have_iface = 1;
        }
    }

    if (!have_iface) {
        strcpy(o->state, "disconnected");
        strcpy(o->connectivity, "disconnected");
        read_dns(o->dns, sizeof(o->dns));
        return LE_OK;
    }
    if (!strcmp(operstate, "up"))
        strcpy(o->state, "connected");
    else if (!strcmp(operstate, "down"))
        strcpy(o->state, "disconnected");
    else
        copy_string(o->state, sizeof(o->state), operstate);
    copy_string(o->connectivity, sizeof(o->connectivity),
                !strcmp(o->state, "disconnected") ? "disconnected" : "unknown");

    /* MAC is read here for the hardware adapter boundary and public status API. */
    snprintf(path, sizeof(path), "/sys/class/net/%s/address", iface);
    (void)read_line(path, mac, sizeof(mac));
    o->signal = read_wireless_signal(iface);
    (void)read_gateway(iface, o->gateway, sizeof(o->gateway));
    (void)read_ip_address(iface, o->ip, sizeof(o->ip));
    read_dns(o->dns, sizeof(o->dns));
    o->dhcp = o->ip[0] && (!strcmp(o->state, "connected") || o->gateway[0]);
    /* Interface and route presence cannot prove gateway liveness. */
    o->internet = 0;
    return LE_OK;
}

static void read_microphone_mix(struct le_audio_state *o);

/* The owner equaliser and boost from audiod's status.  An older audiod
 * reports neither: the sound is then stock (flat, 0 dB), which is also what
 * any value that does not parse exactly falls back to. */
static void read_owner_eq(const char *response, struct le_audio_state *o)
{
    const char *start = strstr(response, "\"eq\":{"), *end, *p, *q;
    int halves[LE_EQ_BANDS], band, v;
    char preset[LE_EQ_PRESET_MAX];
    size_t len;
    const char *canonical;

    memset(o->eq_halves, 0, sizeof(o->eq_halves));
    snprintf(o->eq_preset, sizeof(o->eq_preset), "flat");
    o->boost_db = 0;
    if (json_get_int(response, "boost_db", &v) > 0 && le_boost_valid(v))
        o->boost_db = v;
    if (!start)
        return;
    start += 5;
    end = strchr(start, '}');
    if (!end)
        return;
    len = (size_t)(end - start) + 1;
    for (band = 0; band < LE_EQ_BANDS; band++)
        if (le_eq_find_number(start, len, le_eq_band_name(band), &halves[band]) != 1)
            return;
    p = strstr(start, "\"preset\":\"");
    if (!p || p > end)
        return;
    p += 10;
    q = strchr(p, '"');
    if (!q || q > end || (size_t)(q - p) >= sizeof(preset))
        return;
    memcpy(preset, p, (size_t)(q - p));
    preset[q - p] = '\0';
    canonical = le_eq_canonical_preset(preset, halves);
    if (!canonical)
        return;
    memcpy(o->eq_halves, halves, sizeof(o->eq_halves));
    snprintf(o->eq_preset, sizeof(o->eq_preset), "%s", canonical);
}

/* Reuse native bounded JSON spans: no prefix integers, duplicate keys,
 * nested impostors, truncated objects or malformed advertised availability. */
static int read_gain_observation(const char *response, const char *prefix, int maximum, int *availability, int output[8])
{
    struct json_member members[128];
    size_t count, i;
    int advertised = 0, available = 0, seen = 0, raw[8] = {0};
    *availability = 0;
    if (json_object_members(response, strlen(response), members, 128, &count) < 0) return LE_IO;
    for (i = 0; i < count; ++i) {
        char key[96];
        int channel, value;
        char available_key[40]; size_t prefix_len = strlen(prefix);
        snprintf(available_key, sizeof(available_key), "%s_available", prefix);
        if (json_string_span(members[i].name - 1, members[i].name_len + 2, key, sizeof(key)) < 0) return LE_IO;
        if (!strcmp(key, available_key)) {
            if (advertised++ || json_bool_span(members[i].value, members[i].value_len, &available) < 0) return LE_IO;
        } else if (!strncmp(key, prefix, prefix_len) && key[prefix_len] == '_' && key[prefix_len+1] >= '0' && key[prefix_len+1] <= '7' && !key[prefix_len+2]) {
            channel = key[prefix_len+1] - '0';
            /* The pinned int_span accepts decimal/exponent prefixes; raw ADC
             * observations require a JSON integer, so exclude those forms. */
            if ((seen & (1 << channel)) || memchr(members[i].value, '.', members[i].value_len) ||
                memchr(members[i].value, 'e', members[i].value_len) || memchr(members[i].value, 'E', members[i].value_len) ||
                json_int_span(members[i].value, members[i].value_len, &value) < 0 || value < 0 || value > maximum) return LE_IO;
            seen |= 1 << channel; raw[channel] = value;
        }
    }
    /* Omission supports older native daemons; advertised true requires all8. */
    if (available) {
        if (seen != 255) return LE_IO;
        memcpy(output, raw, sizeof(raw)); *availability = 1;
    }
    return LE_OK;
}

static int read_micpga(const char *response, struct le_audio_state *o)
{ return read_gain_observation(response, "micpga", 80, &o->micpga_available, o->micpga_raw); }
static int read_dif1(const char *response, struct le_audio_state *o)
{ return read_gain_observation(response, "dif1", 1, &o->dif1_available, o->dif1_raw); }

static int audio(struct le_backend *b, struct le_audio_state *o)
{
    char response[LE_ADAPTER_MSG_MAX];
    int v, found = 0;
    (void)b;
    int rc = adapter_command(LE_ADAPTER_AUDIO_SOCK, "status", NULL,
                              response, sizeof(response));
    if (rc != LE_OK)
        return rc;
    memset(o, 0, sizeof(*o));
    if (json_get_int(response, "volume", &v) > 0) { o->volume = v; found = 1; }
    if (json_get_int(response, "microphone_gain", &v) > 0) { o->microphone_gain = v; found = 1; }
    if (read_micpga(response, o) != LE_OK || read_dif1(response, o) != LE_OK) return LE_IO;
    if (json_get_int(response, "notification_volume", &v) > 0) { o->notification_volume = v; found = 1; }
    if (json_get_bool(response, "muted", &v) > 0) { o->muted = v; found = 1; }
    /* Older audiod builds do not report it; leveling is then off (default). */
    o->volume_leveling = 0;
    /* Older audiod builds have no reply level; replies then follow the master. */
    o->reply_volume = o->volume; o->reply_volume_custom = 0;
    if (json_get_bool(response, "reply_volume_custom", &v) > 0 && v &&
        json_get_int(response, "reply_volume", &v) > 0 && v >= 0 && v <= 100) {
        o->reply_volume = v; o->reply_volume_custom = 1;
    }
    /* Older audiod builds have no duck level; the engine's default applies. */
    o->duck_percent = 25; o->duck_percent_custom = 0;
    if (json_get_bool(response, "duck_percent_custom", &v) > 0 && v &&
        json_get_int(response, "duck_percent", &v) > 0 && v >= 0 && v <= 100) {
        o->duck_percent = v; o->duck_percent_custom = 1;
    } else if (json_get_int(response, "duck_percent", &v) > 0 &&
               v >= 0 && v <= 100) {
        o->duck_percent = v;
    }
    read_owner_eq(response, o);
    if (json_get_bool(response, "volume_leveling", &v) > 0) o->volume_leveling = v;
    else if (json_get_bool(response, "microphone_muted", &v) > 0) { o->muted = v; found = 1; }
    read_microphone_mix(o);
    if (json_get_bool(response, "startup_sound", &v) > 0) { o->startup_sound = v; found = 1; }
    if (json_get_bool(response, "amplifier_on", &v) > 0) { o->amplifier_on = v; found = 1; }
    if (json_get_bool(response, "output_available", &v) > 0) { o->output_available = v; found = 1; }
    strcpy(o->noise_colour, "white");
    o->noise_remaining_seconds = -1;
    if (json_get_bool(response, "noise_active", &v) > 0) { o->noise_active = v; found = 1; }
    if (json_get_int(response, "noise_level", &v) > 0) o->noise_level = v;
    if (json_get_int(response, "noise_remaining_seconds", &v) > 0) o->noise_remaining_seconds = v;
    (void)json_get_string(response, "noise_colour", o->noise_colour, sizeof(o->noise_colour));
    if (json_get_string(response, "noise_source", o->noise_source,
                        sizeof(o->noise_source)) < 1)
        copy_string(o->noise_source, sizeof(o->noise_source),
                    o->noise_colour[0] ? o->noise_colour : "white");
    if (json_get_string(response, "noise_bed", o->noise_bed,
                        sizeof(o->noise_bed)) < 1)
        strcpy(o->noise_bed, "none");
    (void)json_get_int(response, "noise_tempo", &o->noise_tempo);
    (void)json_get_int(response, "noise_fade_seconds", &o->noise_fade_seconds);
    {
        const char *path = getenv("LE_TTS_VOICE_FILE");
        FILE *voice_file;
        if (!path || !path[0])
            path = "/data/libreecho/config/tts-voice";
        strcpy(o->tts_voice, "southern-female");
        voice_file = fopen(path, "r");
        if (voice_file) {
            char selected[32];
            if (fgets(selected, sizeof(selected), voice_file)) {
                selected[strcspn(selected, "\r\n")] = '\0';
                if (!strcmp(selected, "northern-male") ||
                    !strcmp(selected, "southern-female"))
                    strcpy(o->tts_voice, selected);
            }
            fclose(voice_file);
        }
    }
    return found ? LE_OK : LE_IO;
}

static int volume(struct le_backend *b, int value)
{
    char args[64];
    int rc;
    (void)b;
    if (value < 0 || value > 100) return LE_INVALID;
    snprintf(args, sizeof(args), "{\"volume\":%d}", value);
    rc = adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_volume", args);
    if (rc != LE_OK)
        return rc;
    /* A volume change from the web UI is activity for the LED idle auto-off
       (#323). Best effort: ledd being busy or absent never fails the change. */
    (void)adapter_json_command_timeout(LE_ADAPTER_LED_SOCK, "activity",
                                       "{\"source\":\"volume\"}", 200);
    return LE_OK;
}

static int gain(struct le_backend *b, int value)
{
    char args[64];
    (void)b;
    if (value < 0 || value > 100) return LE_INVALID;
    snprintf(args, sizeof(args), "{\"gain\":%d}", value);
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_gain", args);
}

static int mute(struct le_backend *b, int muted)
{
    char args[64];
    (void)b;
    snprintf(args, sizeof(args), "{\"muted\":%s}", muted ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_mute", args);
}

static int volume_leveling(struct le_backend *b, int enabled)
{
    char args[32];
    (void)b;
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_volume_leveling", args);
}

static int reply_volume(struct le_backend *b, int custom, int value)
{
    char args[32];
    (void)b;
    if (custom && (value < 0 || value > 100)) return LE_INVALID;
    if (custom) snprintf(args, sizeof(args), "{\"volume\":%d}", value);
    else snprintf(args, sizeof(args), "{\"custom\":false}");
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_reply_volume", args);
}

static int duck_percent(struct le_backend *b, int custom, int value)
{
    char args[32];
    (void)b;
    if (custom && (value < 0 || value > 100)) return LE_INVALID;
    if (custom) snprintf(args, sizeof(args), "{\"percent\":%d}", value);
    else snprintf(args, sizeof(args), "{\"custom\":false}");
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_duck_percent", args);
}

/* The live mixing mode is micd's; an unreachable micd reports the default. */
static void read_microphone_mix(struct le_audio_state *o)
{
    char response[LE_ADAPTER_MSG_MAX];
    char mode[sizeof(o->microphone_mix)];
    int lane;

    strcpy(o->microphone_mix, "beamformer");
    o->microphone_lane = -1;
    if (adapter_command(LE_ADAPTER_MIC_SOCK, "status", NULL,
                        response, sizeof(response)) != LE_OK)
        return;
    if (json_get_string(response, "microphone_mix", mode, sizeof(mode)) > 0)
        strcpy(o->microphone_mix, mode);
    if (json_get_int(response, "microphone_lane", &lane) > 0 &&
        lane >= -1 && lane <= 6)
        o->microphone_lane = lane;
}

static int microphone_mix(struct le_backend *b, const char *mode)
{
    char args[48];
    (void)b;
    if (!mode || (strcmp(mode, "beamformer") && strcmp(mode, "average") &&
                  strcmp(mode, "single")))
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"mode\":\"%s\"}", mode);
    return adapter_json_command(LE_ADAPTER_MIC_SOCK, "set_mix", args);
}

/* -1 is automatic; 0-6 pick one array microphone for the single mode. */
static int microphone_lane(struct le_backend *b, int lane)
{
    char args[32];
    (void)b;
    if (lane < -1 || lane > 6)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"lane\":%d}", lane);
    return adapter_json_command(LE_ADAPTER_MIC_SOCK, "set_lane", args);
}

static int tone(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "test_tone", NULL);
}

static int tts_voice(struct le_backend *b, const char *voice)
{
    const char *script = getenv("LE_TTS_INIT_SCRIPT");
    const char *argv[4];
    (void)b;
    if (!voice || (strcmp(voice, "northern-male") &&
                   strcmp(voice, "southern-female")))
        return LE_INVALID;
    if (!script || !script[0])
        script = "/etc/init.d/libreecho-ttsd.init";
    if (access(script, X_OK) != 0)
        return LE_NOT_SUPPORTED;
    /* The voice switch is another service's init script: run it under the
       environment boundary so this daemon's ARGS/DAEMON/PIDFILE/LOGFILE do
       not become ttsd's (src/service_env.c). */
    argv[0] = script;
    argv[1] = "switch";
    argv[2] = voice;
    argv[3] = NULL;
    return le_service_command(script, argv) ? LE_IO : LE_OK;
}

static int announce(struct le_backend *b, const char *text)
{
    char args[1200];
    char escaped[1024];
    (void)b;
    if (!text || !text[0])
        return LE_INVALID;
    json_escape(escaped, sizeof(escaped), text);
    if (snprintf(args, sizeof(args), "{\"text\":\"%s\"}", escaped) >=
        (int)sizeof(args))
        return LE_INVALID;
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "speak", args);
}

static int stop_speech(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "stop_speech", NULL);
}

static void parse_profile(const char *json, struct le_led_profile *profile)
{
    int v;
    if (json_get_int(json, "r", &v) > 0) profile->r = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    if (json_get_int(json, "g", &v) > 0) profile->g = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    if (json_get_int(json, "b", &v) > 0) profile->b = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    if (json_get_int(json, "brightness", &v) > 0) profile->brightness = v;
    if (json_get_int(json, "animation_speed", &v) > 0) profile->animation_speed = v;
}

static void parse_led_levels(const char *json,
                             uint8_t levels[LE_LED_PIXELS])
{
    const char *p = strstr(json, "\"visualizer_levels\"");
    size_t i;

    if (!p || !(p = strchr(p, '[')))
        return;
    p++;
    for (i = 0; i < LE_LED_PIXELS; i++) {
        char *end;
        unsigned long value;
        while (isspace((unsigned char)*p))
            p++;
        errno = 0;
        value = strtoul(p, &end, 10);
        if (errno || end == p || value > 255)
            return;
        levels[i] = (uint8_t)value;
        p = end;
        while (isspace((unsigned char)*p))
            p++;
        if (i + 1 < LE_LED_PIXELS) {
            if (*p++ != ',')
                return;
        } else if (*p != ']') {
            return;
        }
    }
}

static int parse_led_pixels(const char *json,
                            struct le_led_pixel pixels[LE_LED_PIXELS])
{
    const char *p = strstr(json, "\"pixels\"");
    size_t i;

    if (!p || !(p = strchr(p, '[')))
        return 0;
    p++;
    for (i = 0; i < LE_LED_PIXELS; i++) {
        const char *end;
        char object[128];
        size_t length;
        int r, g, b;

        while (isspace((unsigned char)*p) || *p == ',')
            p++;
        if (*p != '{' || !(end = strchr(p, '}')))
            return 0;
        length = (size_t)(end - p + 1);
        if (length >= sizeof(object))
            return 0;
        memcpy(object, p, length);
        object[length] = '\0';
        if (json_get_int(object, "r", &r) < 1 ||
            json_get_int(object, "g", &g) < 1 ||
            json_get_int(object, "b", &b) < 1 ||
            r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255)
            return 0;
        pixels[i].r = (uint8_t)r;
        pixels[i].g = (uint8_t)g;
        pixels[i].b = (uint8_t)b;
        p = end + 1;
    }
    return 1;
}

static int led(struct le_backend *b, struct le_led_state *o)
{
    char response[LE_ADAPTER_MSG_MAX], object[LE_ADAPTER_MSG_MAX];
    char profiles[LE_ADAPTER_MSG_MAX];
    (void)b;
    int rc = adapter_command(LE_ADAPTER_LED_SOCK, "status", NULL,
                              response, sizeof(response));
    if (rc != LE_OK)
        return rc;
    memset(o, 0, sizeof(*o));
    if (json_get_bool(response, "animation_active", &o->animation_active) < 0)
        o->animation_active = 0;
    if (json_get_bool(response, "pattern_active", &o->pattern_active) < 0)
        o->pattern_active = 0;
    if (json_get_bool(response, "visualizer_active",
                      &o->visualizer_active) < 0)
        o->visualizer_active = 0;
    /*
     * The music visualizer is on unless it was deliberately turned off, and
     * ledd starts it that way too. Every other flag here defaults to 0, which
     * the memset above already provides, so `< 0` was enough for them -- but
     * json_get_bool answers 0 for an absent key and only -1 for a malformed
     * one, so an ledd whose status omits the field left this reading back as
     * off while the ring was in fact reacting. The UI then showed a toggle
     * that disagreed with the device. `<= 0` is the difference.
     */
    if (json_get_bool(response, "visualizer_enabled",
                      &o->visualizer_enabled) <= 0)
        o->visualizer_enabled = 1;
    /* Off unless ledd says it is on: an older ledd has no direction ring. */
    if (json_get_bool(response, "listening_direction",
                      &o->listening_direction) <= 0)
        o->listening_direction = 0;
    (void)json_get_string(response, "pattern", o->pattern, sizeof(o->pattern));
    (void)json_get_string(response, "visualizer_owner",
                          o->visualizer_owner, sizeof(o->visualizer_owner));
    (void)json_get_string(response, "visualizer_mood",
                          o->visualizer_mood, sizeof(o->visualizer_mood));
    parse_led_levels(response, o->visualizer_levels);
    o->animation_profile = -1;
    if (json_get_string(response, "animation_profile", object, sizeof(object)) > 0) {
        if (!strcmp(object, "listening")) o->animation_profile = 0;
        else if (!strcmp(object, "thinking")) o->animation_profile = 1;
        else if (!strcmp(object, "error")) o->animation_profile = 2;
        else if (!strcmp(object, "dnd")) o->animation_profile = 3;
    }
    if (json_object(response, "current", object, sizeof(object)) ||
        json_object(response, "colour", object, sizeof(object)))
        parse_profile(object, &o->current);
    else
        parse_profile(response, &o->current);
    if (json_object(response, "boot", object, sizeof(object)) ||
        json_object(response, "boot_profile", object, sizeof(object)))
        parse_profile(object, &o->boot);
    if (json_object(response, "night", object, sizeof(object))) {
        int v;
        if (json_get_bool(object, "enabled", &v) > 0) o->night_enabled = v;
        if (json_get_bool(object, "active", &v) > 0) o->night_active = v;
        if (json_get_int(object, "start_minute", &v) > 0) o->night_start_minute = v;
        if (json_get_int(object, "end_minute", &v) > 0) o->night_end_minute = v;
    }
    if (json_object(response, "profiles", profiles, sizeof(profiles))) {
        if (json_object(profiles, "listening", object, sizeof(object))) parse_profile(object, &o->listening);
        if (json_object(profiles, "thinking", object, sizeof(object))) parse_profile(object, &o->thinking);
        if (json_object(profiles, "error", object, sizeof(object))) parse_profile(object, &o->error);
        if (json_object(profiles, "dnd", object, sizeof(object))) parse_profile(object, &o->dnd);
        if (json_object(profiles, "night", object, sizeof(object))) parse_profile(object, &o->night);
    }
    if (!parse_led_pixels(response, o->pixels)) {
        size_t i;
        for (i = 0; i < LE_LED_PIXELS; i++) {
            o->pixels[i].r = (uint8_t)((o->current.r *
                                      o->current.brightness + 50) / 100);
            o->pixels[i].g = (uint8_t)((o->current.g *
                                      o->current.brightness + 50) / 100);
            o->pixels[i].b = (uint8_t)((o->current.b *
                                      o->current.brightness + 50) / 100);
        }
    }
    /* Sleep/idle/output/music mirror ledd's status exactly; absent keys keep
       the zeroed defaults the memset above already set. */
    if (json_get_string(response, "idle_mode", object, sizeof(object)) > 0) {
        if (!strcmp(object, "indicator"))
            o->idle_mode = 1;
        else if (!strcmp(object, "always"))
            o->idle_mode = 2;
        else if (!strcmp(object, "aurora"))
            o->idle_mode = 3;
        else
            o->idle_mode = 0;
    }
    if (json_object(response, "idle_auto_off", object, sizeof(object))) {
        int minutes = 0, asleep = 0;

        if (json_get_int(object, "minutes", &minutes) > 0 &&
            (minutes == 0 || minutes == 5 || minutes == 10 ||
             minutes == 30 || minutes == 60))
            o->idle_auto_off_minutes = minutes;
        if (json_get_bool(object, "asleep", &asleep) > 0)
            o->idle_asleep = asleep;
    }
    if (json_object(response, "sleep_light", object, sizeof(object))) {
        if (json_get_string(object, "mode", o->sleep_light.mode,
                            sizeof(o->sleep_light.mode)) < 1)
            strcpy(o->sleep_light.mode, "off");
        (void)json_get_bool(object, "active", &o->sleep_light.active);
        (void)json_get_int(object, "brightness", &o->sleep_light.brightness);
        (void)json_get_int(object, "period_ms", &o->sleep_light.period_ms);
        (void)json_get_int(object, "timer_minutes",
                           &o->sleep_light.timer_minutes);
        (void)json_get_int(object, "remaining_ms",
                           &o->sleep_light.remaining_ms);
        (void)json_get_bool(object, "restore_on_boot",
                            &o->sleep_light.restore_on_boot);
    } else {
        strcpy(o->sleep_light.mode, "off");
    }
    if (json_object(response, "output", object, sizeof(object))) {
        (void)json_get_int(object, "effective_brightness",
                           &o->output.effective_brightness);
        (void)json_get_int(object, "frame_load", &o->output.frame_load);
        (void)json_get_int(object, "max_load", &o->output.max_load);
        (void)json_get_bool(object, "limited", &o->output.limited);
        (void)json_get_bool(object, "slew_limited", &o->output.slew_limited);
    }
    if (json_object(response, "music", object, sizeof(object))) {
        (void)json_get_bool(object, "active", &o->music.active);
        if (json_get_string(object, "grammar", o->music.grammar,
                            sizeof(o->music.grammar)) < 1)
            strcpy(o->music.grammar, "none");
        if (json_get_string(object, "effect", o->music.effect,
                            sizeof(o->music.effect)) < 1)
            strcpy(o->music.effect, "none");
        (void)json_get_uint(object, "session", &o->music.session);
    } else {
        strcpy(o->music.grammar, "none");
        strcpy(o->music.effect, "none");
    }
    return LE_OK;
}

static int colour(struct le_backend *b, uint8_t r, uint8_t g, uint8_t bl)
{
    char args[96];
    (void)b;
    snprintf(args, sizeof(args), "{\"r\":%u,\"g\":%u,\"b\":%u}", r, g, bl);
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "set_colour", args);
}

static int brightness(struct le_backend *b, int value)
{
    char args[64];
    (void)b;
    if (value < 0 || value > 100) return LE_INVALID;
    snprintf(args, sizeof(args), "{\"brightness\":%d}", value);
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "set_brightness", args);
}

static int visualizer_enabled(struct le_backend *b, int enabled)
{
    char args[64];
    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"enabled\":%s}",
             enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_LED_SOCK,
                                "set_visualizer_enabled", args);
}

static int led_listening_direction(struct le_backend *b, int enabled)
{
    char args[64];
    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"enabled\":%s}",
             enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_LED_SOCK,
                                "set_listening_direction", args);
}

static int boot_led(struct le_backend *b, const struct le_led_profile *profile)
{
    char args[128];
    (void)b;
    if (!profile) return LE_INVALID;
    snprintf(args, sizeof(args),
             "{\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d,\"animation_speed\":%d}",
             profile->r, profile->g, profile->b, profile->brightness,
             profile->animation_speed);
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "set_boot_profile", args);
}

static int led_profile(struct le_backend *b, const char *name,
                       const struct le_led_profile *profile)
{
    char args[192];
    (void)b;
    if (!name || !profile ||
        (strcmp(name, "listening") && strcmp(name, "thinking") &&
         strcmp(name, "error") && strcmp(name, "dnd") &&
         strcmp(name, "night")) ||
        profile->brightness < 0 || profile->brightness > 100)
        return LE_INVALID;
    snprintf(args, sizeof(args),
             "{\"name\":\"%s\",\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%d}",
             name, profile->r, profile->g, profile->b, profile->brightness);
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "set_profile", args);
}

static int night(struct le_backend *b, int enabled, int start, int end)
{
    char args[128];

    (void)b;
    if (start < 0 || start > 1439 || end < 0 || end > 1439)
        return LE_INVALID;
    snprintf(args, sizeof(args),
             "{\"enabled\":%d,\"start_minute\":%d,\"end_minute\":%d}",
             enabled ? 1 : 0, start, end);
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "set_night", args);
}

static int led_test(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "test", NULL);
}

/*
 * Preview one bundled sound. The name is validated by the caller and again by
 * audiod, which refuses anything that is not a plain sample name -- the name
 * becomes a path under the sounds directory, so neither side trusts it alone.
 */
static int sound_sample(struct le_backend *b, const char *name)
{
    char args[96];

    (void)b;
    if (!name || !*name)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"name\":\"%s\"}", name);
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "sample", args);
}

static int scan(struct le_backend *b, struct le_wifi_scan *o)
{
    char response[LE_ADAPTER_MSG_MAX], array[LE_ADAPTER_MSG_MAX];
    char object[512];
    const char *p;
    int rc;
    (void)b;

    /* The kernel scanner has a 12 s total deadline; keep the reply budget
       above it while HTTP handles scans in a bounded API worker. */
    rc = adapter_command_timeout(LE_ADAPTER_NETWORK_SOCK, "scan", NULL,
                                 response, sizeof(response), 15000);
    if (rc != LE_OK)
        return rc;
    memset(o, 0, sizeof(*o));
    p = strstr(response, "\"networks\"");
    p = p ? strchr(p, '[') : NULL;
    if (!p || !json_container(p, '[', ']', array, sizeof(array)))
        return LE_IO;
    p = array + 1;
    while (o->count < LE_MAX_WIFI && (p = strchr(p, '{')) != NULL) {
        if (!json_container(p, '{', '}', object, sizeof(object)))
            break;
        if (json_get_string(object, "ssid", o->networks[o->count].ssid,
                            sizeof(o->networks[o->count].ssid)) > 0) {
            if (json_get_string(object, "security", o->networks[o->count].security,
                                sizeof(o->networks[o->count].security)) < 1)
                strcpy(o->networks[o->count].security, "unknown");
            if (json_get_string(object, "capabilities",
                                o->networks[o->count].capabilities,
                                sizeof(o->networks[o->count].capabilities)) < 1)
                o->networks[o->count].capabilities[0] = '\0';
            if (json_get_string(object, "band", o->networks[o->count].band,
                                sizeof(o->networks[o->count].band)) < 1)
                strcpy(o->networks[o->count].band, "unknown");
            if (json_get_int(object, "signal", &o->networks[o->count].signal) < 1)
                o->networks[o->count].signal = 0;
            if (json_get_int(object, "rssi_dbm", &o->networks[o->count].rssi_dbm) < 1)
                o->networks[o->count].rssi_dbm = -1;
            if (json_get_int(object, "frequency_mhz",
                             &o->networks[o->count].frequency_mhz) < 1)
                o->networks[o->count].frequency_mhz = 0;
            if (json_get_int(object, "channel", &o->networks[o->count].channel) < 1)
                o->networks[o->count].channel = 0;
            if (json_get_bool(object, "wpa2_attempt",
                              &o->networks[o->count].wpa2_attempt) < 1)
                o->networks[o->count].wpa2_attempt =
                    !strcmp(o->networks[o->count].security, "wpa2") ||
                    !strcmp(o->networks[o->count].security, "wpa3-transition");
            if (o->networks[o->count].signal < 0) o->networks[o->count].signal = 0;
            if (o->networks[o->count].signal > 100) o->networks[o->count].signal = 100;
            ++o->count;
        }
        p += strlen(object);
    }
    return LE_OK;
}

static int connect_wifi(struct le_backend *b, const struct le_wifi_credentials *credentials)
{
    char ssid[LE_TEXT * 2], psk[sizeof(credentials->password) * 2];
    char security[sizeof(credentials->security) * 2];
    char args[sizeof(ssid) + sizeof(psk) + sizeof(security) + 64];
    const char *security_value;
    (void)b;
    if (!credentials || !credentials->ssid[0]) return LE_INVALID;
    if (credentials->security[0] &&
        strcmp(credentials->security, "open") &&
        strcmp(credentials->security, "wpa2"))
        return LE_INVALID;
    security_value = credentials->security[0] ? credentials->security : "wpa2";
    json_escape(ssid, sizeof(ssid), credentials->ssid);
    json_escape(psk, sizeof(psk), credentials->password);
    json_escape(security, sizeof(security), security_value);
    if (snprintf(args, sizeof(args),
                 "{\"ssid\":\"%s\",\"psk\":\"%s\",\"security\":\"%s\"}",
                 ssid, psk, security) >= (int)sizeof(args))
        return LE_INVALID;
    return adapter_json_command_timeout(LE_ADAPTER_NETWORK_SOCK, "connect",
                                        args, 120000);
}

static int disconnect_wifi(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_NETWORK_SOCK, "disconnect", NULL);
}

static int hostname(struct le_backend *b, const char *name)
{
    size_t i, length;
    int rc;
    (void)b;
    if (!name) return LE_INVALID;
    length = strlen(name);
    if (!length || length >= 64 || name[0] == '-' ||
        name[length - 1] == '-')
        return LE_INVALID;
    for (i = 0; i < length; i++)
        if (!isalnum((unsigned char)name[i]) && name[i] != '-')
            return LE_INVALID;
    if (sethostname(name, length) != 0)
        return LE_IO;
    rc = adapter_json_command_timeout(LE_ADAPTER_AIRPLAY_SOCK,
                                      "refresh_hostname", NULL, 40000);
    return rc == LE_NOT_SUPPORTED ? LE_OK : rc;
}

static int wake(struct le_backend *b, struct le_wake_word_state *o)
{
    char response[LE_ADAPTER_MSG_MAX];
    int v, rc, found = 0, capture, inference;
    long long frames;
    (void)b;
    rc = adapter_command(LE_ADAPTER_WAKEWORD_SOCK, "status", NULL,
                         response, sizeof(response));
    if (rc != LE_OK) return rc;
    memset(o, 0, sizeof(*o));
    if (json_get_bool(response, "enabled", &v) > 0) { o->enabled = v; found = 1; }
    if (json_get_string(response, "wake_word", o->wake_word, sizeof(o->wake_word)) > 0) found = 1;
    if (json_get_string(response, "model_status", o->model_status, sizeof(o->model_status)) > 0) found = 1;
    if (json_get_int(response, "sensitivity", &v) > 0) { o->sensitivity = v; found = 1; }
    if (json_get_int(response, "cooldown_ms", &v) > 0) o->cooldown_ms = v;
    if (json_get_int(response, "detected_count", &v) > 0) o->detected_count = v;
    if (json_get_int(response, "cpu_cost", &v) > 0) o->cpu_cost = v;
    if (json_get_int(response, "memory_cost_mb", &v) > 0) o->memory_cost_mb = v;
    o->capture_age_ms = o->inference_age_ms = -1;
    if (json_get_bool(response, "model_loaded", &o->model_loaded) == 1 &&
        json_get_bool(response, "capture_active", &capture) == 1 &&
        json_get_bool(response, "inference_active", &inference) == 1 &&
        json_get_int64(response, "processed_frames", &frames) == 1 && frames >= 0 &&
        json_get_int(response, "capture_age_ms", &o->capture_age_ms) == 1 && o->capture_age_ms >= -1 &&
        json_get_int(response, "inference_age_ms", &o->inference_age_ms) == 1 && o->inference_age_ms >= -1) {
        o->health_available = 1;
        o->processed_frames = (unsigned long long)frames;
        o->capture_active = capture && frames > 0 && le_wake_recent(o->capture_age_ms, LE_WAKE_CAPTURE_STALE_MS);
        o->inference_active = inference && o->model_loaded && le_wake_recent(o->inference_age_ms, LE_WAKE_INFERENCE_STALE_MS);
    }
    return found ? LE_OK : LE_IO;
}

static int wake_set(struct le_backend *b, const char *word)
{
    char escaped[LE_TEXT * 2], args[LE_TEXT * 2 + 16];
    (void)b;
    if (!word || !word[0] || strlen(word) >= LE_TEXT) return LE_INVALID;
    json_escape(escaped, sizeof(escaped), word);
    if (snprintf(args, sizeof(args), "{\"word\":\"%s\"}", escaped) >= (int)sizeof(args)) return LE_INVALID;
    return adapter_json_command(LE_ADAPTER_WAKEWORD_SOCK, "set_word", args);
}

/*
 * Render a phrase and leave it where the capture mux will pick it up. The mux
 * plays it into the pipeline in place of the microphones without interrupting
 * the stream, so wake, STT and the assistant see it exactly as if it had been
 * spoken in the room.
 *
 * Only an image that ships the mux can do this: micd falls back to the plain
 * codec capture when the mux is absent (init/libreecho-micd.init), and nothing
 * would ever pick the phrase up (LibreEcho#411, UI#514).
 */
#ifndef LE_MIC_INJECT_DIR
#define LE_MIC_INJECT_DIR "/run/libreecho/mic-inject"
#endif
#ifndef LE_CAPTURE_MUX_PATH
#define LE_CAPTURE_MUX_PATH "/usr/local/sbin/libreecho-capture-mux"
#endif
/* The mux takes a pending phrase between capture periods (tens of ms), so a
 * pending.raw older than this was never going to be played. active.raw is
 * removed when playback ends; one older than the longest phrase means the mux
 * died mid-phrase. */
#define LE_MIC_INJECT_PENDING_STALE_S 10
#define LE_MIC_INJECT_ACTIVE_STALE_S 120

/* 1 when path exists and is younger than max_age_s; a stale one is removed so
 * it cannot block every later phrase. */
static int mic_inject_busy(const char *path, time_t max_age_s)
{
    struct stat st;
    time_t now = time(NULL);

    if (lstat(path, &st) != 0)
        return 0;
    if (now >= st.st_mtime && now - st.st_mtime > max_age_s) {
        (void)unlink(path);
        return 0;
    }
    return 1;
}

static int simulate_audio(struct le_backend *b, const char *text)
{
    char args[1024], escaped[768];

    (void)b;
    if (!text || !text[0])
        return LE_INVALID;
    if (strlen(text) >= sizeof(escaped) / 2)
        return LE_INVALID;
    if (access(LE_CAPTURE_MUX_PATH, X_OK) != 0)
        return LE_NOT_SUPPORTED;
    json_escape(escaped, sizeof(escaped), text);
    if (mkdir(LE_MIC_INJECT_DIR, 0755) < 0 && errno != EEXIST)
        return LE_IO;
    /*
     * One slot, so refuse rather than overwrite. pending.raw is audio the mux
     * has not started yet and active.raw is audio it is playing; rendering
     * over either one silently discards or delays an utterance, and the
     * caller -- watching for a wake that never comes for the phrase it
     * thinks it sent -- reads that as the phrase having failed.
     */
    if (mic_inject_busy(LE_MIC_INJECT_DIR "/pending.raw",
                        LE_MIC_INJECT_PENDING_STALE_S) ||
        mic_inject_busy(LE_MIC_INJECT_DIR "/active.raw",
                        LE_MIC_INJECT_ACTIVE_STALE_S))
        return LE_BUSY;
    snprintf(args, sizeof(args),
             "{\"text\":\"%s\",\"path\":\"%s\"}",
             escaped, LE_MIC_INJECT_DIR "/pending.raw");
    return adapter_json_command(LE_ADAPTER_TTS_SOCK, "render", args);
}

/*
 * Internet radio. The player is a separate daemon so a stalled stream cannot
 * block this one; these are thin pass-throughs to its control socket.
 */
static int radio_play(struct le_backend *b, const char *url)
{
    char args[1024], escaped[768];

    (void)b;
    if (!url || !url[0] || strlen(url) >= sizeof(escaped) / 2)
        return LE_INVALID;
    json_escape(escaped, sizeof(escaped), url);
    snprintf(args, sizeof(args), "{\"url\":\"%s\"}", escaped);
    return adapter_json_command(LE_ADAPTER_RADIO_SOCK, "play", args);
}

static int radio_stop(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_RADIO_SOCK, "stop", NULL);
}

/*
 * title and station are the ICY fields radiod read off the stream. They are
 * routinely empty -- plenty of stations send no metadata at all -- and an
 * empty one means "the stream did not say", not "ask again".
 */
static int radio_playing(struct le_backend *b, struct le_radio_status *o)
{
    char response[LE_ADAPTER_MSG_MAX];
    int rc, v;

    (void)b;
    memset(o, 0, sizeof(*o));
    rc = adapter_command(LE_ADAPTER_RADIO_SOCK, "status", NULL,
                         response, sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_bool(response, "playing", &v) > 0)
        o->playing = v;
    (void)json_get_string(response, "url", o->url, sizeof(o->url));
    (void)json_get_string(response, "title", o->title, sizeof(o->title));
    (void)json_get_string(response, "station", o->station,
                          sizeof(o->station));
    if (json_get_bool(response, "opus", &v) > 0)
        o->opus = v;
    return LE_OK;
}

static int noise_start(struct le_backend *b, const char *colour, int level,
                       int minutes)
{
    char args[128];

    (void)b;
    if (!colour || (strcmp(colour, "white") && strcmp(colour, "pink") &&
                    strcmp(colour, "brown")))
        return LE_INVALID;
    if (level < 1 || level > 100 || minutes < 0 || minutes > 600)
        return LE_INVALID;
    snprintf(args, sizeof(args),
             "{\"colour\":\"%s\",\"level\":%d,\"minutes\":%d}",
             colour, level, minutes);
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "noise_start", args);
}

static int noise_stop(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "noise_stop", NULL);
}

static int sensitivity(struct le_backend *b, int value)
{
    char args[64];
    (void)b;
    if (value < 0 || value > 100) return LE_INVALID;
    snprintf(args, sizeof(args), "{\"sensitivity\":%d}", value);
    return adapter_json_command(LE_ADAPTER_WAKEWORD_SOCK, "set_sensitivity", args);
}

static int wake_test(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_WAKEWORD_SOCK, "test", NULL);
}

static int bluetooth_address_valid(const char *address)
{
    int i;

    if (!address || strlen(address) != 17)
        return 0;
    for (i = 0; i < 17; ++i) {
        if ((i + 1) % 3 == 0) {
            if (address[i] != ':')
                return 0;
        } else if (!((address[i] >= '0' && address[i] <= '9') ||
                     (address[i] >= 'a' && address[i] <= 'f') ||
                     (address[i] >= 'A' && address[i] <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static void bluetooth_parse_devices(const char *response, const char *key,
                                    struct le_bluetooth_device *devices,
                                    size_t *count)
{
    const char *array;
    const char *end;
    const char *object;

    *count = 0;
    array = strstr(response, key);
    if (!array || !(array = strchr(array, '[')))
        return;
    end = strchr(array, ']');
    if (!end)
        return;
    object = array + 1;
    while (*count < LE_MAX_BLUETOOTH_DEVICES &&
           (object = strstr(object, "{\"address\"")) != NULL && object < end) {
        const char *object_end = strchr(object, '}');
        char item[512];
        size_t length;
        struct le_bluetooth_device *device = &devices[*count];

        if (!object_end || object_end > end)
            break;
        length = (size_t)(object_end - object + 1);
        if (length >= sizeof(item))
            break;
        memcpy(item, object, length);
        item[length] = '\0';
        memset(device, 0, sizeof(*device));
        if (json_get_string(item, "address", device->address,
                            sizeof(device->address)) < 1)
            break;
        (void)json_get_string(item, "name", device->name, sizeof(device->name));
        (void)json_get_int(item, "type", &device->type);
        (void)json_get_int(item, "rssi", &device->rssi);
        (void)json_get_bool(item, "rssi_valid", &device->rssi_valid);
        (void)json_get_bool(item, "paired", &device->paired);
        (void)json_get_bool(item, "connected", &device->connected);
        ++*count;
        object = object_end + 1;
    }
}

static int bluetooth(struct le_backend *b, struct le_bluetooth_state *o)
{
    /* Reported here rather than on the network page: the adapter's address
       belongs with the adapter. */

    char response[LE_ADAPTER_MSG_MAX];
    int rc;

    (void)b;
    rc = adapter_command(LE_ADAPTER_BLUETOOTH_SOCK, "status", NULL,
                         response, sizeof(response));
    if (rc != LE_OK)
        return rc;
    memset(o, 0, sizeof(*o));
    (void)json_get_string(response, "state", o->state, sizeof(o->state));
    (void)json_get_string(response, "transport", o->transport,
                          sizeof(o->transport));
    (void)json_get_string(response, "hci", o->hci, sizeof(o->hci));
    (void)json_get_string(response, "local_name", o->local_name,
                          sizeof(o->local_name));
    (void)json_get_string(response, "last_error", o->last_error,
                          sizeof(o->last_error));
    (void)json_get_string(response, "last_disconnect_reason",
                          o->last_disconnect_reason,
                          sizeof(o->last_disconnect_reason));
    (void)json_get_string(response, "last_connect_failed_status",
                          o->last_connect_failed_status,
                          sizeof(o->last_connect_failed_status));
    (void)json_get_string(response, "profile_state", o->profile_state,
                          sizeof(o->profile_state));
    (void)json_get_string(response, "profile_error", o->profile_error,
                          sizeof(o->profile_error));
    (void)json_get_bool(response, "available", &o->available);
    (void)json_get_bool(response, "enabled", &o->enabled);
    (void)json_get_bool(response, "activation_attempted",
                        &o->activation_attempted);
    (void)json_get_bool(response, "scanning", &o->scanning);
    (void)json_get_bool(response, "pairing", &o->pairing);
    (void)json_get_bool(response, "pairing_mode", &o->pairing_mode);
    (void)json_get_bool(response, "classic", &o->classic);
    (void)json_get_bool(response, "le", &o->le);
    (void)json_get_bool(response, "ssp", &o->ssp);
    (void)json_get_bool(response, "secure_connection", &o->secure_connection);
    (void)json_get_bool(response, "connectable", &o->connectable);
    (void)json_get_bool(response, "discoverable", &o->discoverable);
    (void)json_get_bool(response, "bondable", &o->bondable);
    (void)json_get_bool(response, "sdp", &o->profile_sdp);
    (void)json_get_bool(response, "a2dp_sink", &o->profile_a2dp_sink);
    (void)json_get_bool(response, "avrcp", &o->profile_avrcp);
    (void)json_get_bool(response, "rfcomm", &o->profile_rfcomm);
    (void)json_get_bool(response, "bnep", &o->profile_bnep);
    (void)json_get_bool(response, "hidp", &o->profile_hidp);
    (void)json_get_bool(response, "wall_clock_enabled", &o->wall_clock_enabled);
    (void)json_get_bool(response, "wall_clock_connected", &o->wall_clock_connected);
    bluetooth_parse_devices(response, "\"discovered\"", o->discovered,
                            &o->discovered_count);
    bluetooth_parse_devices(response, "\"known_devices\"", o->known,
                            &o->known_count);
    if (o->pairing)
        (void)json_get_string(response, "address", o->pending_pairing.address,
                              sizeof(o->pending_pairing.address));
    (void)json_get_int(response, "type", &o->pending_pairing.type);
    (void)json_get_string(response, "method", o->pending_pairing.method,
                          sizeof(o->pending_pairing.method));
    {
        int value;
        if (json_get_int(response, "value", &value) > 0 && value >= 0)
            o->pending_pairing.value = (unsigned int)value;
    }
    read_bt_factory_mac(o->address_factory, sizeof(o->address_factory));
    read_live_mac("/sys/class/bluetooth/hci0/address", o->address,
                  sizeof(o->address));
    return LE_OK;
}

static int bluetooth_set(struct le_backend *b, int enabled)
{
    char args[32];

    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"enabled\":%s}",
             enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK,
                                "set_enabled", args);
}

static int bluetooth_scan(struct le_backend *b, int start)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK,
                                start ? "scan" : "scan_stop", NULL);
}

static int bluetooth_pair(struct le_backend *b, const char *address, int type,
                          int io_capability)
{
    char args[128];

    (void)b;
    if (!bluetooth_address_valid(address) || type < 0 || type > 255 ||
        io_capability < 0 || io_capability > 4)
        return LE_INVALID;
    snprintf(args, sizeof(args),
             "{\"address\":\"%s\",\"type\":%d,\"io_capability\":%d}",
             address, type, io_capability);
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK, "pair", args);
}

static int bluetooth_unpair(struct le_backend *b, const char *address, int type)
{
    char args[96];

    (void)b;
    if (!bluetooth_address_valid(address) || type < 0 || type > 255)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"address\":\"%s\",\"type\":%d}",
             address, type);
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK, "unpair", args);
}

static int bluetooth_disconnect(struct le_backend *b, const char *address,
                                int type)
{
    char args[96];

    (void)b;
    if (!bluetooth_address_valid(address) || type < 0 || type > 255)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"address\":\"%s\",\"type\":%d}",
             address, type);
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK, "disconnect", args);
}

static int bluetooth_pairing_response(struct le_backend *b, const char *address,
                                      int type, const char *method,
                                      unsigned int value, const char *pin)
{
    char args[192];
    const char *command;

    (void)b;
    if (!bluetooth_address_valid(address) || type < 0 || type > 255 || !method)
        return LE_INVALID;
    if (!strcmp(method, "confirm")) {
        command = "pair_confirm";
        snprintf(args, sizeof(args), "{\"address\":\"%s\",\"type\":%d}",
                 address, type);
    } else if (!strcmp(method, "reject")) {
        command = "pair_reject";
        snprintf(args, sizeof(args), "{\"address\":\"%s\",\"type\":%d}",
                 address, type);
    } else if (!strcmp(method, "passkey")) {
        command = "pair_passkey";
        if (value > 999999)
            return LE_INVALID;
        snprintf(args, sizeof(args),
                 "{\"address\":\"%s\",\"type\":%d,\"passkey\":%u}",
                 address, type, value);
    } else if (!strcmp(method, "pin")) {
        size_t i;
        command = "pair_pin";
        if (!pin || !pin[0] || strlen(pin) > 16)
            return LE_INVALID;
        for (i = 0; pin[i]; ++i)
            if ((unsigned char)pin[i] < 0x20 || pin[i] == '"' || pin[i] == '\\')
                return LE_INVALID;
        snprintf(args, sizeof(args),
                 "{\"address\":\"%s\",\"type\":%d,\"pin\":\"%s\"}",
                 address, type, pin);
    } else {
        return LE_INVALID;
    }
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK, command, args);
}

static int bluetooth_controller_setting(struct le_backend *b, const char *command,
                                         int enabled)
{
    char args[32];

    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"enabled\":%s}",
             enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK, command, args);
}

static int bluetooth_discoverable(struct le_backend *b, int enabled)
{
    return bluetooth_controller_setting(b, "set_discoverable", enabled);
}

static int bluetooth_connectable(struct le_backend *b, int enabled)
{
    return bluetooth_controller_setting(b, "set_connectable", enabled);
}

static int bluetooth_clock_resync(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_BLUETOOTH_SOCK, "clock_resync", NULL);
}

static int bluetooth_wall_clock(struct le_backend *b, int enabled)
{
    return bluetooth_controller_setting(b, "set_wall_clock", enabled);
}

static int bluetooth_pairing_mode(struct le_backend *b, int enabled)
{
    return bluetooth_controller_setting(b, "pairing_mode", enabled);
}

#ifndef LE_ADAPTER_TIMER_SOCK
#define LE_ADAPTER_TIMER_SOCK "/run/libreecho/timer.sock"
#endif

/*
 * Walk the objects of a JSON array. json.c reads scalars from an object but
 * has no array support, and the timer list is the first place that needs it.
 * Rather than teach the parser arrays, find each {...} in the value and hand
 * it to the existing scalar getters -- the entries are flat objects, so brace
 * counting is enough and there is nothing to nest wrongly.
 */
static const char *next_array_object(const char *cursor, char *out,
                                     size_t size)
{
    int depth = 0;
    int in_string = 0;
    int escaped = 0;
    size_t used = 0;

    if (!cursor)
        return NULL;
    while (*cursor && *cursor != '{') {
        if (*cursor == ']')
            return NULL;
        ++cursor;
    }
    if (!*cursor)
        return NULL;
    for (; *cursor; ++cursor) {
        if (used + 1 < size)
            out[used++] = *cursor;
        if (in_string) {
            if (escaped)
                escaped = 0;
            else if (*cursor == '\\')
                escaped = 1;
            else if (*cursor == '"')
                in_string = 0;
            continue;
        }
        if (*cursor == '"') {
            in_string = 1;
            continue;
        }
        if (*cursor == '{')
            ++depth;
        if (*cursor == '}') {
            --depth;
            if (!depth) {
                out[used] = '\0';
                return cursor + 1;
            }
        }
    }
    return NULL;
}

static int timer_valid_utf8(const char *text, size_t length)
{
    const unsigned char *p = (const unsigned char *)text;
    size_t i = 0;

    while (i < length) {
        unsigned char c = p[i];

        if (c <= 0x7f) {
            ++i;
        } else if (c >= 0xc2 && c <= 0xdf) {
            if (i + 1 >= length || (p[i + 1] & 0xc0) != 0x80)
                return 0;
            i += 2;
        } else if (c == 0xe0) {
            if (i + 2 >= length || p[i + 1] < 0xa0 ||
                p[i + 1] > 0xbf || (p[i + 2] & 0xc0) != 0x80)
                return 0;
            i += 3;
        } else if ((c >= 0xe1 && c <= 0xec) ||
                   (c >= 0xee && c <= 0xef)) {
            if (i + 2 >= length || (p[i + 1] & 0xc0) != 0x80 ||
                (p[i + 2] & 0xc0) != 0x80)
                return 0;
            i += 3;
        } else if (c == 0xed) {
            if (i + 2 >= length || p[i + 1] < 0x80 ||
                p[i + 1] > 0x9f || (p[i + 2] & 0xc0) != 0x80)
                return 0;
            i += 3;
        } else if (c == 0xf0) {
            if (i + 3 >= length || p[i + 1] < 0x90 ||
                p[i + 1] > 0xbf || (p[i + 2] & 0xc0) != 0x80 ||
                (p[i + 3] & 0xc0) != 0x80)
                return 0;
            i += 4;
        } else if (c >= 0xf1 && c <= 0xf3) {
            if (i + 3 >= length || (p[i + 1] & 0xc0) != 0x80 ||
                (p[i + 2] & 0xc0) != 0x80 ||
                (p[i + 3] & 0xc0) != 0x80)
                return 0;
            i += 4;
        } else if (c == 0xf4) {
            if (i + 3 >= length || p[i + 1] < 0x80 ||
                p[i + 1] > 0x8f || (p[i + 2] & 0xc0) != 0x80 ||
                (p[i + 3] & 0xc0) != 0x80)
                return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static int timer_entry_parse(const char *entry, struct le_timer_entry *item)
{
    long long id = 0;
    long long remaining = 0;

    if (!entry || !item || !json_valid_object(entry, strlen(entry)))
        return 0;
    if (json_get_int64_top_level(entry, "id", &id) != 1 || id <= 0 ||
        id > UINT_MAX ||
        json_get_int64_top_level(entry, "seconds_remaining", &remaining) != 1 ||
        remaining < 0 || remaining > LONG_MAX ||
        json_get_string_top_level(entry, "kind", item->kind,
                                  sizeof(item->kind)) != 1 ||
        json_get_string_top_level(entry, "state", item->state,
                                  sizeof(item->state)) != 1)
        return 0;
    if (json_get_string_top_level(entry, "label", item->label,
                                  sizeof(item->label)) != 1)
        return 0;
    /* The repeat fields arrived with weekly alarms. Absent means a countdown
       or a one-off alarm; present values must be in range. */
    {
        long long days = 0, hour = -1, minute = -1;
        int has_days, has_hour, has_minute;

        has_days = json_get_int64_top_level(entry, "repeat_days", &days);
        has_hour = json_get_int64_top_level(entry, "hour", &hour);
        has_minute = json_get_int64_top_level(entry, "minute", &minute);
        if ((has_days != 1 && has_days != 0) || (has_hour != 1 && has_hour != 0) ||
            (has_minute != 1 && has_minute != 0))
            return 0;
        if (has_days == 1 && (days < 0 || days > 0x7fLL))
            return 0;
        if (has_hour == 1 && (hour < -1 || hour > 23))
            return 0;
        if (has_minute == 1 && (minute < -1 || minute > 59))
            return 0;
        item->repeat_days = has_days == 1 ? (unsigned)days : 0U;
        item->hour = has_hour == 1 ? (int)hour : -1;
        item->minute = has_minute == 1 ? (int)minute : -1;
    }
    if (!timer_valid_utf8(item->label, strlen(item->label)))
        return 0;
    if ((strcmp(item->kind, "countdown") && strcmp(item->kind, "alarm") &&
         strcmp(item->kind, "reminder")) ||
        (strcmp(item->state, "pending") && strcmp(item->state, "ringing")))
        return 0;
    item->id = (unsigned)id;
    item->seconds_remaining = (long)remaining;
    return 1;
}

static int timer_array_parse(const char *array, size_t array_size,
                             struct le_timer_list *out)
{
    const char *cursor;
    const char *end;
    char entry[512];

    if (!array || array_size < 2 || array[0] != '[' ||
        array[array_size - 1] != ']')
        return 0;
    cursor = array + 1;
    end = array + array_size - 1;
    while (cursor < end && isspace((unsigned char)*cursor))
        ++cursor;
    if (cursor == end)
        return 1;
    for (;;) {
        const char *next;

        if (cursor >= end || *cursor != '{' ||
            out->count >= (int)(sizeof(out->items) / sizeof(out->items[0])))
            return 0;
        next = next_array_object(cursor, entry, sizeof(entry));
        if (!next || next > end ||
            !timer_entry_parse(entry, &out->items[out->count]))
            return 0;
        ++out->count;
        cursor = next;
        while (cursor < end && isspace((unsigned char)*cursor))
            ++cursor;
        if (cursor == end)
            return 1;
        if (*cursor != ',')
            return 0;
        ++cursor;
        while (cursor < end && isspace((unsigned char)*cursor))
            ++cursor;
    }
}

#ifdef LE_TIMER_JSON_TEST
const char *le_test_next_array_object(const char *cursor, char *out,
                                      size_t size)
{
    return next_array_object(cursor, out, size);
}
#endif

static int timers(struct le_backend *b, struct le_timer_list *o)
{
    char response[LE_ADAPTER_MSG_MAX];
    const char *array;
    size_t array_size;
    long long count;
    int actual_ringing;
    int i;
    int rc;
    (void)b;

    memset(o, 0, sizeof(*o));
    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "status", NULL, response,
                         sizeof(response));
    if (rc != LE_OK) {
        /* A missing daemon is a normal unavailable capability, but a live
           daemon that times out or speaks malformed protocol is an outage. */
        if (rc == LE_NOT_SUPPORTED)
            return LE_OK;
        return rc;
    }
    if (!json_valid_object(response, strlen(response)) ||
        json_get_int64_top_level(response, "ringing", &count) != 1 ||
        count < 0 || count > INT_MAX)
        return LE_IO;
    o->ringing = (int)count;
    if (json_get_int64_top_level(response, "missed", &count) != 1 ||
        count < 0 || count > INT_MAX)
        return LE_IO;
    o->missed = (int)count;
    if (json_get_array_top_level(response, "timers", &array, &array_size) != 1 ||
        !timer_array_parse(array, array_size, o))
        return LE_IO;
    actual_ringing = 0;
    for (i = 0; i < o->count; ++i)
        actual_ringing += !strcmp(o->items[i].state, "ringing");
    if (actual_ringing != o->ringing)
        return LE_IO;
    o->available = 1;
    return LE_OK;
}

static int timer_add(struct le_backend *b, int seconds, const char *label,
                     unsigned *id)
{
    char response[LE_ADAPTER_MSG_MAX];
    char args[256];
    char escaped[128];
    long long value = 0;
    int rc;
    (void)b;

    json_escape(escaped, sizeof(escaped), label ? label : "");
    snprintf(args, sizeof(args), "{\"seconds\":%d,\"label\":\"%s\"}",
             seconds, escaped);
    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "add", args, response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_int64_top_level(response, "id", &value) != 1 || value <= 0 ||
        value > UINT_MAX)
        return LE_IO;
    if (id)
        *id = (unsigned)value;
    return LE_OK;
}

/* An alarm is a wall-clock instant; the daemon refuses it while the clock is
   not credible, and that refusal arrives as an ordinary adapter error. */
static int timer_add_alarm(struct le_backend *b, long long epoch,
                           const char *label, unsigned *id)
{
    char response[LE_ADAPTER_MSG_MAX];
    char args[256];
    char escaped[128];
    long long value = 0;
    int rc;
    (void)b;

    if (epoch < 1 || epoch > INT_MAX)
        return LE_INVALID;
    json_escape(escaped, sizeof(escaped), label ? label : "");
    snprintf(args, sizeof(args), "{\"epoch\":%lld,\"label\":\"%s\"}",
             epoch, escaped);
    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "add_alarm", args, response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_int64_top_level(response, "id", &value) != 1 || value <= 0 ||
        value > UINT_MAX)
        return LE_IO;
    if (id)
        *id = (unsigned)value;
    return LE_OK;
}

/* A weekly alarm. The daemon computes the next occurrence on the device's
   local clock, so DST and the timezone are handled in one place. */
static int timer_add_repeat(struct le_backend *b, int hour, int minute,
                            unsigned days, const char *label, unsigned *id)
{
    char response[LE_ADAPTER_MSG_MAX];
    char args[256];
    char escaped[128];
    long long value = 0;
    int rc;
    (void)b;

    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        !(days & 0x7fU) || (days & ~0x7fU))
        return LE_INVALID;
    json_escape(escaped, sizeof(escaped), label ? label : "");
    snprintf(args, sizeof(args),
             "{\"hour\":%d,\"minute\":%d,\"days\":%u,\"label\":\"%s\"}",
             hour, minute, days, escaped);
    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "add_repeat", args, response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_int64_top_level(response, "id", &value) != 1 || value <= 0 ||
        value > UINT_MAX)
        return LE_IO;
    if (id)
        *id = (unsigned)value;
    return LE_OK;
}

/* A spoken reminder at hour:minute. Zero days is a one-off. The daemon owns
   the next-occurrence rule and the speaking; this only places the record. */
static int timer_add_reminder(struct le_backend *b, int hour, int minute,
                              unsigned days, const char *label, unsigned *id)
{
    char response[LE_ADAPTER_MSG_MAX];
    char args[256];
    char escaped[128];
    long long value = 0;
    int rc;
    (void)b;

    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || (days & ~0x7fU))
        return LE_INVALID;
    json_escape(escaped, sizeof(escaped), label ? label : "");
    snprintf(args, sizeof(args),
             "{\"hour\":%d,\"minute\":%d,\"days\":%u,\"label\":\"%s\"}",
             hour, minute, days, escaped);
    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "add_reminder", args, response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_int64_top_level(response, "id", &value) != 1 || value <= 0 ||
        value > UINT_MAX)
        return LE_IO;
    if (id)
        *id = (unsigned)value;
    return LE_OK;
}

/* Snooze every ringing alarm. The count tells the caller whether anything
   was ringing, so a press with nothing to snooze can do something else. */
static int timer_snooze(struct le_backend *b, int *snoozed)
{
    char response[LE_ADAPTER_MSG_MAX];
    long long value = 0;
    int rc;
    (void)b;

    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "snooze", "{}", response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_int64_top_level(response, "snoozed", &value) != 1 ||
        value < 0 || value > INT_MAX)
        return LE_IO;
    if (snoozed)
        *snoozed = (int)value;
    return LE_OK;
}

/* Sunrise lead time (UI #447). timerd owns the setting and validates it. */
static int timer_sunrise_get(struct le_backend *b, int *minutes)
{
    char response[LE_ADAPTER_MSG_MAX];
    long long value = 0;
    int rc;
    (void)b;

    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "sunrise_get", "{}", response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_int64_top_level(response, "lead_minutes", &value) != 1 ||
        value < 0 || value > INT_MAX)
        return LE_IO;
    if (minutes)
        *minutes = (int)value;
    return LE_OK;
}

static int timer_sunrise_set(struct le_backend *b, int minutes)
{
    char response[LE_ADAPTER_MSG_MAX];
    char args[48];
    int rc;
    (void)b;

    if (minutes != 0 && (minutes < 5 || minutes > 30))
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"lead_minutes\":%d}", minutes);
    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "sunrise_set", args, response,
                         sizeof(response));
    return rc;
}

static int timer_cancel(struct le_backend *b, unsigned id)
{
    char response[LE_ADAPTER_MSG_MAX];
    char args[64];
    (void)b;

    snprintf(args, sizeof(args), "{\"id\":%u}", id);
    return adapter_command(LE_ADAPTER_TIMER_SOCK, "cancel", args, response,
                           sizeof(response));
}

static int timer_dismiss(struct le_backend *b, int *stopped)
{
    char response[LE_ADAPTER_MSG_MAX];
    long long dismissed = 0;
    int rc;
    (void)b;

    rc = adapter_command(LE_ADAPTER_TIMER_SOCK, "dismiss", "{}", response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_int64_top_level(response, "dismissed", &dismissed) != 1 ||
        dismissed < 0 || dismissed > INT_MAX)
        return LE_IO;
    if (stopped)
        *stopped = (int)dismissed;
    return LE_OK;
}

static int airplay(struct le_backend *b, struct le_airplay_state *o)
{
    char response[LE_ADAPTER_MSG_MAX];
    int rc;
    (void)b;
    rc = adapter_command(LE_ADAPTER_AIRPLAY_SOCK, "status", NULL,
                         response, sizeof(response));
    if (rc != LE_OK)
        return rc;
    memset(o, 0, sizeof(*o));
    o->available = 0;
    (void)json_get_bool(response, "available", &o->available);
    (void)json_get_bool(response, "enabled", &o->enabled);
    (void)json_get_bool(response, "nqptp_running", &o->nqptp_running);
    (void)json_get_bool(response, "shairport_running", &o->shairport_running);
    (void)json_get_string(response, "playback_state", o->playback_state,
                          sizeof(o->playback_state));
    (void)json_get_string(response, "source", o->source,
                          sizeof(o->source));
    (void)json_get_string(response, "title", o->title, sizeof(o->title));
    (void)json_get_string(response, "artist", o->artist, sizeof(o->artist));
    (void)json_get_string(response, "album", o->album, sizeof(o->album));
    o->playing = !strcmp(o->playback_state, "playing");
    return LE_OK;
}

/*
 * Spotify Connect, served by a librespot-based daemon on the media bus.
 *
 * "installed" is answered by whether the daemon binary is in the image, not by
 * whether it is running: the device can legitimately have the feature switched
 * off, and a UI that cannot tell those apart offers a toggle that does nothing.
 * A device without the payload reports installed=0 and the page says so.
 */
#define LE_SPOTIFY_DAEMON "/usr/local/sbin/libreecho-spotifyd"

static int spotify(struct le_backend *b, struct le_spotify_state *o)
{
    char document[512];

    (void)b;
    memset(o, 0, sizeof(*o));
    copy_string(o->status, sizeof(o->status), "unavailable");
    copy_string(o->device_name, sizeof(o->device_name), "LibreEcho");
    o->installed = access(LE_SPOTIFY_DAEMON, X_OK) == 0;
    if (!o->installed)
        return LE_OK;
    copy_string(o->status, sizeof(o->status), "stopped");
    if (adapter_command(LE_ADAPTER_SPOTIFY_SOCK, "status", NULL,
                        document, sizeof(document)) == LE_OK) {
        int value = 0;
        if (json_get_bool(document, "enabled", &value) > 0)
            o->enabled = value ? 1 : 0;
        if (json_get_bool(document, "playing", &value) > 0)
            o->playing = value ? 1 : 0;
        (void)json_get_string(document, "device_name", o->device_name,
                              sizeof(o->device_name));
        copy_string(o->status, sizeof(o->status),
                    o->playing ? "playing" : (o->enabled ? "ready" : "stopped"));
    }
    return LE_OK;
}

static int spotify_set(struct le_backend *b, int enabled)
{
    char args[32];

    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    if (access(LE_SPOTIFY_DAEMON, X_OK) != 0)
        return LE_NOT_SUPPORTED;
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_SPOTIFY_SOCK, "set_enabled", args);
}

static int airplay_set(struct le_backend *b, int enabled)
{
    char args[32];
    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"enabled\":%s}",
             enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_AIRPLAY_SOCK, "set_enabled", args);
}

/* The Sendspin player's own control socket (status and pairing token). */
#define LE_SENDSPIN_SOCK "/run/libreecho/sendspin.sock"

static int sendspin(struct le_backend *b, struct le_sendspin_state *o)
{
    char response[LE_ADAPTER_MSG_MAX];
    int rc;
    (void)b;
    memset(o, 0, sizeof(*o));
    rc = adapter_command(LE_ADAPTER_AIRPLAY_SOCK, "status", NULL,
                         response, sizeof(response));
    if (rc != LE_OK)
        return rc;
    (void)json_get_bool(response, "sendspin_available", &o->installed);
    (void)json_get_bool(response, "sendspin_enabled", &o->enabled);
    (void)json_get_bool(response, "sendspin_running", &o->running);
    /* The owner's setting is kept by the supervisor, so it reads even while stopped. */
    (void)json_get_bool(response, "sendspin_unpaired_access", &o->unpaired_access);
    if (!o->running ||
        adapter_command(LE_SENDSPIN_SOCK, "status", NULL, response,
                        sizeof(response)) != LE_OK)
        return LE_OK;
    {
        char trust[16] = "";
        (void)json_get_bool(response, "listening", &o->listening);
        (void)json_get_bool(response, "discoverable", &o->discoverable);
        (void)json_get_bool(response, "connected", &o->connected);
        (void)json_get_bool(response, "streaming", &o->streaming);
        (void)json_get_bool(response, "time_synced", &o->time_synced);
        (void)json_get_bool(response, "muted", &o->muted);
        (void)json_get_int(response, "volume", &o->volume);
        (void)json_get_string(response, "trust", trust, sizeof(trust));
        (void)json_get_string(response, "server", o->server, sizeof(o->server));
        o->paired = o->connected && !strcmp(trust, "paired");
    }
    return LE_OK;
}

static int sendspin_set(struct le_backend *b, int enabled)
{
    char args[32];
    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_AIRPLAY_SOCK, "set_sendspin_enabled", args);
}

static int sendspin_pairing_token(struct le_backend *b, char *out, size_t size)
{
    char response[LE_ADAPTER_MSG_MAX];
    int rc;
    (void)b;
    rc = adapter_command(LE_SENDSPIN_SOCK, "pairing_token", NULL, response,
                         sizeof(response));
    if (rc != LE_OK)
        return rc;
    if (json_get_string(response, "token", out, size) < 1 || strncmp(out, "SP:", 3)) {
        memset(out, 0, size);
        return LE_IO;
    }
    memset(response, 0, sizeof(response));
    return LE_OK;
}

static int sendspin_reset_pairing(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_AIRPLAY_SOCK, "reset_sendspin_pairing", "{}");
}

static int sendspin_set_unpaired(struct le_backend *b, int enabled)
{
    char args[32];
    (void)b;
    if (enabled != 0 && enabled != 1)
        return LE_INVALID;
    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    return adapter_json_command(LE_ADAPTER_AIRPLAY_SOCK, "set_sendspin_unpaired", args);
}

static int playback(struct le_backend *b, struct le_playback_state *o)
{
    struct le_airplay_state airplay_state;
    char document[768];
    char active[32];
    int have_runtime_state = 0;

    memset(o, 0, sizeof(*o));
    copy_string(o->state, sizeof(o->state), "idle");
    active[0] = '\0';
    if (read_line("/run/libreecho-audio/status.json", document,
                  sizeof(document)) == 0) {
        char parsed_state[24];

        parsed_state[0] = '\0';
        if (json_get_string(document, "state", parsed_state,
                            sizeof(parsed_state)) > 0 &&
            (!strcmp(parsed_state, "idle") ||
             !strcmp(parsed_state, "playing") ||
             !strcmp(parsed_state, "system") ||
             !strcmp(parsed_state, "announcing") ||
             !strcmp(parsed_state, "alarm"))) {
            copy_string(o->state, sizeof(o->state), parsed_state);
            have_runtime_state = 1;
        }
        (void)json_get_string(document, "active", active, sizeof(active));
        (void)json_get_bool(document, "media", &o->media_active);
        (void)json_get_bool(document, "system", &o->system_active);
        (void)json_get_bool(document, "announcement",
                            &o->announcement_active);
        (void)json_get_bool(document, "alarm", &o->alarm_active);
    }

    if (active[0])
        copy_string(o->source, sizeof(o->source), active);
    else if (!strcmp(o->state, "system"))
        copy_string(o->source, sizeof(o->source), "system");
    else if (!strcmp(o->state, "announcing"))
        copy_string(o->source, sizeof(o->source), "announcement");
    else if (!strcmp(o->state, "alarm"))
        copy_string(o->source, sizeof(o->source), "alarm");

    if (airplay(b, &airplay_state) == LE_OK && airplay_state.playing &&
        (!have_runtime_state || o->media_active ||
         !strcmp(o->state, "playing"))) {
        if (!have_runtime_state) {
            copy_string(o->state, sizeof(o->state), "playing");
            o->media_active = 1;
        }
        copy_string(o->source, sizeof(o->source), "airplay2");
        copy_string(o->title, sizeof(o->title), airplay_state.title);
        copy_string(o->artist, sizeof(o->artist), airplay_state.artist);
        copy_string(o->album, sizeof(o->album), airplay_state.album);
        o->metadata_available = o->title[0] || o->artist[0] || o->album[0];
    }
    return LE_OK;
}

static int linux_reboot(struct le_backend *b)
{
    (void)b;
    le_log_info("backend: reboot requested");
    sync();
    return reboot(LINUX_REBOOT_CMD_RESTART) == 0 ? LE_OK : LE_IO;
}

static int linux_shutdown(struct le_backend *b)
{
    (void)b;
    le_log_info("backend: shutdown requested");
    sync();
    return reboot(LINUX_REBOOT_CMD_POWER_OFF) == 0 ? LE_OK : LE_IO;
}

/*
 * Restart into the installer. This only leaves the one-shot request for the
 * init supervisor, which writes the bootloader command to misc and performs
 * the reboot itself; the daemon never reboots here and never touches block
 * devices. The request is published atomically: a temporary file is written,
 * synced and hard-linked into place, so the supervisor can never read a
 * partial "fastboot" token.
 */
static int file_says_fastboot(const char *path)
{
    char contents[10];
    struct stat status;
    ssize_t length;
    int fd;

    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    if (fstat(fd, &status) < 0 || !S_ISREG(status.st_mode)) {
        (void)close(fd);
        return 0;
    }
    length = read(fd, contents, sizeof(contents));
    (void)close(fd);
    if (length == 8)
        return memcmp(contents, "fastboot", 8) == 0;
    return length == 9 && memcmp(contents, "fastboot\n", 9) == 0;
}

static int write_reboot_request(const char *request_path)
{
    static const char request[] = "fastboot\n";
    char temporary[PATH_MAX];
    ssize_t written;
    int fd, saved_errno;

    if (!request_path || !request_path[0] ||
        snprintf(temporary, sizeof(temporary), "%s.webd", request_path) >=
            (int)sizeof(temporary)) {
        errno = EINVAL;
        return -1;
    }
    (void)unlink(temporary);
    fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    written = write(fd, request, sizeof(request) - 1);
    if (written != (ssize_t)(sizeof(request) - 1)) {
        saved_errno = written < 0 ? errno : EIO;
        (void)close(fd);
        (void)unlink(temporary);
        errno = saved_errno;
        return -1;
    }
    if (fsync(fd) < 0) {
        saved_errno = errno;
        (void)close(fd);
        (void)unlink(temporary);
        errno = saved_errno;
        return -1;
    }
    if (close(fd) < 0) {
        saved_errno = errno;
        (void)unlink(temporary);
        errno = saved_errno;
        return -1;
    }
    if (link(temporary, request_path) < 0) {
        saved_errno = errno;
        (void)unlink(temporary);
        if (saved_errno == EEXIST && file_says_fastboot(request_path))
            return 0;
        errno = saved_errno;
        return -1;
    }
    (void)unlink(temporary);
    return 0;
}

static int linux_reboot_bootloader(struct le_backend *b)
{
    const char *request_path = getenv("LIBREECHO_REBOOT_REQUEST");

    (void)b;
    if (geteuid() != 0)
        return LE_NOT_SUPPORTED;
    if (!request_path || !request_path[0])
        request_path = "/tmp/reboot.request";
    le_log_info("backend: reboot to bootloader requested");
    if (write_reboot_request(request_path) != 0) {
        le_log_error("backend: reboot to bootloader request could not be written");
        return LE_IO;
    }
    return LE_OK;
}

/*
 * The services that must be stopped before the persistent state is removed.
 *
 * Clearing files while their writer is still running is a race, and three
 * different kinds of writer exist on this image:
 *
 *  - the supervisor. libreecho-watchdogd probes these daemons and starts any
 *    that stops answering, so a deliberate stop looks to it like a failure and
 *    it would bring the writer back mid-reset. It is stopped first, and it is
 *    restarted with the rest when the reset refuses.
 *  - the daemons that own a reset-scoped file: btd
 *    (config/bluetooth.devices, config/bluetooth.keys), ledd
 *    (config/led-state.json), timerd (config/timers), agentd
 *    (config/agent.json, secrets/openai-codex.json) and waked
 *    (config/wake-dump-seconds and the capture audio it writes to
 *    config/wake-dump.raw).
 *  - networkd, the only component that can ask wpa_supplicant to SAVE_CONFIG,
 *    which is what writes config/wpa_supplicant.conf; a stack that saves Wi-Fi
 *    credentials after the clear would defeat the reset.
 *  - micd, which owns no reset-scoped file and is here for waked: the two are
 *    one unit, and the pair is the reason the restart order below is not the
 *    table order.
 *
 * waked is the one writer whose file is created after its startup work rather
 * than from configuration it holds: with the one-shot dump request in place it
 * opens config/wake-dump.raw only once its model and microphone are ready. A
 * reset that scanned the directory before that open would leave recorded
 * microphone audio inside the reset scope across the reboot, so waked is
 * quiesced like the other state owners.
 *
 * micd and waked are one unit, exactly as they are for the supervisor
 * (src/adapter/watchdogd.c): waked connects to the mono stream micd offers
 * once and has no reconnect path, and micd offers that stream once, so a waked
 * restarted against a micd that already handed its stream out fails with
 * "microphone stream: Protocol error" and costs the device its wake word until
 * the next reboot. Stopping micd ends the stream waked is holding, so the
 * reset stops the consumer before the producer and brings the pair back as a
 * unit, micd first -- the order the supervisor uses for the same two.
 *
 * timed, buttond, logd and the remaining voice, AirPlay and mDNS daemons (sttd,
 * ttsd, wyomingd, airplayd, mdnsd) are deliberately absent: they read the
 * persistent configuration or write only to /run, so none of them can recreate
 * reset-scoped state between the clear and the reboot.
 */
static const char *const factory_reset_services[] = {
    "/etc/init.d/libreecho-watchdogd.init",
    "/etc/init.d/libreecho-btd.init",
    "/etc/init.d/libreecho-ledd.init",
    "/etc/init.d/libreecho-networkd.init",
    "/etc/init.d/libreecho-timerd.init",
    "/etc/init.d/libreecho-agentd.init",
    "/etc/init.d/libreecho-waked.init",
    "/etc/init.d/libreecho-micd.init"
};

#define FACTORY_RESET_SERVICE_COUNT \
    (sizeof(factory_reset_services) / sizeof(factory_reset_services[0]))

/*
 * The capture unit in the order it is restored: producer before consumer.
 * Stopping runs the other way round, which is why the table above stops waked
 * before micd.
 */
static const char *const factory_reset_capture[] = {
    "/etc/init.d/libreecho-micd.init",
    "/etc/init.d/libreecho-waked.init"
};

static int run_service_action(const char *script, const char *action)
{
    const char *argv[3];

    /* Factory reset stops and restarts the Bluetooth, timer and assistant
       services while the Web daemon is the caller, so it crosses the same
       environment boundary as any other service control. */
    argv[0] = script;
    argv[1] = action;
    argv[2] = NULL;
    return le_service_command(script, argv);
}

static size_t factory_reset_index(const char *script)
{
    size_t i;

    for (i = 0; i < FACTORY_RESET_SERVICE_COUNT; ++i)
        if (!strcmp(factory_reset_services[i], script))
            return i;
    return FACTORY_RESET_SERVICE_COUNT;
}

/*
 * Put the capture unit back. Either member having been stopped means the pair
 * is no longer usable: micd offered its stream once and waked consumed it, so
 * a waked restarted without a fresh micd fails with a protocol error. micd is
 * stopped first -- a no-op when the reset already stopped it, and the one thing
 * that makes the restart work when it did not -- and the pair is left alone
 * entirely when neither member was running, so a wake word that was disabled
 * before the reset stays disabled.
 */
static void restore_factory_reset_capture(const unsigned char *stopped)
{
    size_t producer = factory_reset_index(factory_reset_capture[0]);
    size_t consumer = factory_reset_index(factory_reset_capture[1]);

    if (producer >= FACTORY_RESET_SERVICE_COUNT ||
        consumer >= FACTORY_RESET_SERVICE_COUNT)
        return;
    if (!stopped[producer] && !stopped[consumer])
        return;
    /* A micd that survived the quiesce has already offered its stream, so it
       has to be replaced before waked can attach to it; when the reset stopped
       it, the start below is the only step left. */
    if (!stopped[producer])
        (void)run_service_action(factory_reset_services[producer], "stop");
    (void)run_service_action(factory_reset_services[producer], "start");
    (void)run_service_action(factory_reset_services[consumer], "start");
}

static void resume_factory_reset_services(const unsigned char *stopped)
{
    size_t i;
    size_t producer = factory_reset_index(factory_reset_capture[0]);
    size_t consumer = factory_reset_index(factory_reset_capture[1]);

    /* Table order, so the supervisor is back before the services it watches and
       a refused reset leaves the device as supervised as it found it. The
       capture unit is the exception: it comes back last and as a unit, after
       the micd the restarted waked has to attach to. */
    for (i = 0; i < FACTORY_RESET_SERVICE_COUNT; ++i) {
        if (!stopped[i] || i == producer || i == consumer)
            continue;
        (void)run_service_action(factory_reset_services[i], "start");
    }
    restore_factory_reset_capture(stopped);
}

static int quiesce_factory_reset_services(unsigned char *stopped)
{
    size_t i;

    memset(stopped, 0, FACTORY_RESET_SERVICE_COUNT);
    for (i = 0; i < FACTORY_RESET_SERVICE_COUNT; ++i) {
        if (access(factory_reset_services[i], X_OK) != 0 ||
            run_service_action(factory_reset_services[i], "status") != 0)
            continue;
        if (run_service_action(factory_reset_services[i], "stop") != 0 ||
            run_service_action(factory_reset_services[i], "status") == 0) {
            resume_factory_reset_services(stopped);
            return -1;
        }
        stopped[i] = 1;
    }
    return 0;
}

static int clear_legacy_bluetooth_state(void)
{
    static const char *const paths[] = {
        "/etc/libreecho/bluetooth.devices",
        "/etc/libreecho/bluetooth.keys"
    };
    size_t i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        if (unlink(paths[i]) != 0 && errno != ENOENT)
            return -1;
    }
    return 0;
}

static int factory_reset(struct le_backend *b)
{
    const char *data_root = getenv("LIBREECHO_DATA_ROOT");
    unsigned char stopped[FACTORY_RESET_SERVICE_COUNT];
    int result;

    if (geteuid() != 0)
        return LE_NOT_SUPPORTED;
    if (!data_root || !data_root[0])
        data_root = "/data/libreecho";
    le_log_info("backend: factory reset requested");
    if (quiesce_factory_reset_services(stopped) != 0) {
        le_log_error("backend: persistent-state daemons could not be stopped");
        return LE_IO;
    }
    if (clear_legacy_bluetooth_state() != 0 ||
        le_factory_reset_clear(data_root) != 0) {
        resume_factory_reset_services(stopped);
        le_log_error("backend: persistent factory reset failed");
        return LE_IO;
    }
    sync();
    result = linux_reboot(b);
    if (result != LE_OK)
        resume_factory_reset_services(stopped);
    return result;
}

static int tick(struct le_backend *b)
{
    (void)b;
    return LE_OK;
}

static int control(struct le_backend *b, const char *action, const char *value)
{
    (void)b;
    (void)action;
    (void)value;
    return LE_NOT_SUPPORTED;
}

static void destroy(struct le_backend *b)
{
    free(b->data);
}

/*
 * Extended noise. Only the fields the caller actually supplied are put on the
 * wire: a negative number or an empty string means "not supplied", so the
 * daemon keeps its current value instead of being forced to a default. The
 * same discipline applies to sleep_light below.
 */
#define LE_JSON_FIELD(...)                                                     \
    do {                                                                       \
        n = snprintf(args + used, sizeof(args) - used, "%s",                   \
                     first ? "" : ",");                                        \
        if (n < 0 || (size_t)n >= sizeof(args) - used)                         \
            return LE_IO;                                                      \
        used += (size_t)n;                                                     \
        first = 0;                                                             \
        n = snprintf(args + used, sizeof(args) - used, __VA_ARGS__);           \
        if (n < 0 || (size_t)n >= sizeof(args) - used)                         \
            return LE_IO;                                                      \
        used += (size_t)n;                                                     \
    } while (0)

static int noise_start_ex(struct le_backend *b, const struct le_noise_request *r)
{
    char args[320];
    size_t used = 0;
    int first = 1, n;

    (void)b;
    if (!r)
        return LE_INVALID;
    args[used++] = '{';
    if (r->source[0])
        LE_JSON_FIELD("\"source\":\"%s\"", r->source);
    if (r->bed[0])
        LE_JSON_FIELD("\"bed\":\"%s\"", r->bed);
    if (r->level >= 0)
        LE_JSON_FIELD("\"level\":%d", r->level);
    if (r->minutes >= 0)
        LE_JSON_FIELD("\"minutes\":%d", r->minutes);
    if (r->tempo >= 0)
        LE_JSON_FIELD("\"tempo\":%d", r->tempo);
    if (r->fade_seconds >= 0)
        LE_JSON_FIELD("\"fade_seconds\":%d", r->fade_seconds);
    args[used++] = '}';
    args[used] = '\0';
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "noise_start", args);
}

static int led_idle_mode(struct le_backend *b, const char *mode, int auto_off)
{
    char args[96];

    (void)b;
    if (!mode || (strcmp(mode, "off") && strcmp(mode, "indicator") &&
                  strcmp(mode, "always") && strcmp(mode, "aurora")))
        return LE_INVALID;
    if (auto_off != -1 && auto_off != 0 && auto_off != 5 && auto_off != 10 &&
        auto_off != 30 && auto_off != 60)
        return LE_INVALID;
    if (auto_off >= 0)
        snprintf(args, sizeof(args),
                 "{\"mode\":\"%s\",\"auto_off_minutes\":%d}", mode, auto_off);
    else
        snprintf(args, sizeof(args), "{\"mode\":\"%s\"}", mode);
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "set_idle_mode", args);
}

static int led_sleep(struct le_backend *b, const struct le_led_sleep_request *r)
{
    char args[256];
    size_t used = 0;
    int first = 1, n;

    (void)b;
    if (!r || !r->mode[0])
        return LE_INVALID;
    args[used++] = '{';
    LE_JSON_FIELD("\"mode\":\"%s\"", r->mode);
    if (r->brightness >= 0)
        LE_JSON_FIELD("\"brightness\":%d", r->brightness);
    if (r->period_ms >= 0)
        LE_JSON_FIELD("\"period_ms\":%d", r->period_ms);
    if (r->timer_minutes >= 0)
        LE_JSON_FIELD("\"timer_minutes\":%d", r->timer_minutes);
    if (r->restore_on_boot >= 0)
        LE_JSON_FIELD("\"restore_on_boot\":%s",
                      r->restore_on_boot ? "true" : "false");
    args[used++] = '}';
    args[used] = '\0';
    return adapter_json_command(LE_ADAPTER_LED_SOCK, "sleep_light", args);
}

#undef LE_JSON_FIELD

static int recovery_configure(struct le_backend *b, int enabled,
                              int auto_enabled, int timeout_ms)
{
    char args[96];

    (void)b;
    if (timeout_ms < 30000 || timeout_ms > 600000)
        return LE_INVALID;
    snprintf(args, sizeof(args),
             "{\"enabled\":%s,\"auto_enabled\":%s,\"auto_timeout_ms\":%d}",
             enabled ? "true" : "false", auto_enabled ? "true" : "false",
             timeout_ms);
    return adapter_json_command(LE_ADAPTER_NETWORK_SOCK, "recovery_configure",
                                args);
}

/*
 * Owner prepare/reveal. recovery_prepare ensures the per-device secret exists;
 * recovery_psk reveals {ssid,psk}. The core refuses the reveal while the
 * captive AP is serving, so a captive client can never obtain it. The web layer
 * additionally requires an authenticated owner session and CSRF.
 */
static int recovery_prepare(struct le_backend *b, char *out, size_t size)
{
    char prepared[LE_ADAPTER_MSG_MAX];
    int rc;

    (void)b;
    if (out && size)
        out[0] = '\0';
    rc = adapter_command(LE_ADAPTER_NETWORK_SOCK, "recovery_prepare", NULL,
                         prepared, sizeof(prepared));
    if (rc != LE_OK)
        return rc;
    return adapter_command(LE_ADAPTER_NETWORK_SOCK, "recovery_psk", NULL, out,
                           size);
}

static int recovery_stop(struct le_backend *b)
{
    (void)b;
    return adapter_json_command(LE_ADAPTER_NETWORK_SOCK, "recovery_stop", NULL);
}

/*
 * Do not disturb. audiod owns the silence (chimes, press tones, samples and
 * wake chirps; alarms pass) and persists the switch; esphomed reads the same
 * flag for Home Assistant announcements. The ring shows the saved
 * do-not-disturb theme as a steady pattern owned by "dnd", so the saved ring
 * colour is never overwritten and the pattern clears when the switch is off.
 */
static int do_not_disturb(struct le_backend *b, int enabled)
{
    char args[256];
    struct le_led_state led_state;
    int rc;

    snprintf(args, sizeof(args), "{\"enabled\":%s}", enabled ? "true" : "false");
    rc = adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_do_not_disturb", args);
    if (rc != LE_OK)
        return rc;
    if (!enabled) {
        (void)adapter_json_command(LE_ADAPTER_LED_SOCK, "pattern",
                                   "{\"name\":\"stop\",\"owner\":\"dnd\"}");
        return LE_OK;
    }
    /* The sound is already silenced; a missing ring is reported by the log
     * of ledd, not as a failed switch. */
    if (led(b, &led_state) != LE_OK)
        return LE_OK;
    snprintf(args, sizeof(args),
             "{\"name\":\"solid\",\"r\":%u,\"g\":%u,\"b\":%u,"
             "\"brightness\":%d,\"repeats\":0,\"owner\":\"dnd\"}",
             led_state.dnd.r, led_state.dnd.g, led_state.dnd.b,
             led_state.dnd.brightness);
    (void)adapter_json_command(LE_ADAPTER_LED_SOCK, "pattern", args);
    return LE_OK;
}

/* Owner equaliser and speaker boost: audiod persists them and publishes the
 * engine's tone.conf / boost.conf. */
static int owner_eq(struct le_backend *b, const char *preset, const int *halves)
{
    char args[160];
    (void)b;
    if (le_eq_json(args, sizeof(args), preset, halves) < 0) return LE_INVALID;
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_tone", args);
}

static int speaker_boost(struct le_backend *b, int db)
{
    char args[32];
    (void)b;
    snprintf(args, sizeof(args), "{\"boost_db\":%d}", db);
    return adapter_json_command(LE_ADAPTER_AUDIO_SOCK, "set_boost", args);
}

static const struct le_backend_ops ops = {
    destroy, status, device,
    audio, volume, gain, mute, tone, tts_voice, announce, stop_speech,
    noise_start, noise_stop, simulate_audio, radio_play, radio_stop, radio_playing,
    led, colour, brightness, visualizer_enabled, boot_led, led_profile, night,
    led_test,
    network, scan, connect_wifi, disconnect_wifi, hostname,
    wake, wake_set, sensitivity, wake_test,
    bluetooth, bluetooth_set, bluetooth_scan, bluetooth_pair,
    bluetooth_unpair, bluetooth_disconnect, bluetooth_pairing_response,
    bluetooth_discoverable, bluetooth_connectable, bluetooth_pairing_mode,
    bluetooth_clock_resync, bluetooth_wall_clock,
    airplay, airplay_set, playback,
    linux_reboot, linux_shutdown, factory_reset, tick, control,
    spotify, spotify_set,
    light,
    sound_sample,
    timers, timer_add, timer_cancel, timer_dismiss, timer_add_alarm,
    noise_start_ex, led_idle_mode, led_sleep,
    recovery_configure, recovery_prepare, recovery_stop,
    network_portal,
    linux_reboot_bootloader,
    volume_leveling,
    sendspin, sendspin_set, sendspin_pairing_token, sendspin_reset_pairing,
    reply_volume,
    microphone_mix, microphone_lane,
    timer_add_repeat, timer_snooze, timer_add_reminder,
    timer_sunrise_get, timer_sunrise_set,
    sendspin_set_unpaired,
    do_not_disturb,
    owner_eq, speaker_boost,
    led_listening_direction,
    duck_percent
};

int le_linux_create(struct le_backend *b, const char *cfg)
{
    struct linux_state *s = calloc(1, sizeof(*s));
    if (!s)
        return LE_IO;
    if (cfg)
        copy_string(s->config, sizeof(s->config), cfg);
    strcpy(s->temp_path, "/sys/class/thermal/thermal_zone0/temp");
    b->data = s;
    b->ops = &ops;
    return LE_OK;
}
