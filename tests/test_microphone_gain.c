/* MIT; CPU-only native ioctl fixtures. Never opens a real device or daemon. */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
static int gain_ioctl(int fd, unsigned long request, ...);
#define ioctl gain_ioctl
#define main unused_audiod_main
#include "../src/adapter/audiod.c"
#undef main
#undef ioctl
#include <assert.h>

static int dif1_values[8], dif1_reads, fail_dif1_read;
static int values[4][2], reads, writes, fail_write, ignore_write, fail_rollback, fail_read;
static int gain_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    struct snd_ctl_elem_value *v;
    int adc;
    assert(fd == 987654); /* Fail if any proposed path touches a real device. */
    va_start(ap, request); v = va_arg(ap, struct snd_ctl_elem_value *); va_end(ap);
    adc = (int)v->id.numid - 1;
    assert(adc >= 0 && adc < 12);
    if (adc >= 4) {
        assert(request == SNDRV_CTL_IOCTL_ELEM_READ); /* No DIF1 write permitted. */
        dif1_reads++;
        if (dif1_reads == fail_dif1_read) return -1;
        v->value.integer.value[0] = dif1_values[adc - 4];
        return 0;
    }
    if (request == SNDRV_CTL_IOCTL_ELEM_READ) {
        reads++;
        if (reads == fail_read) return -1;
        v->value.integer.value[0] = values[adc][0];
        v->value.integer.value[1] = values[adc][1];
        return 0;
    }
    assert(request == SNDRV_CTL_IOCTL_ELEM_WRITE);
    writes++;
    if (writes == fail_write || (fail_rollback && writes > fail_write)) return -1;
    if (writes != ignore_write) {
        values[adc][0] = (int)v->value.integer.value[0];
        values[adc][1] = (int)v->value.integer.value[1];
    }
    return 0;
}

static struct audio_hw fixture(void)
{
    struct audio_hw a;
    int i;
    memset(&a, 0, sizeof(a)); a.ctl_fd = 987654;
    dif1_reads = fail_dif1_read = 0; memset(dif1_values, 0, sizeof(dif1_values));
    reads = writes = fail_write = ignore_write = fail_rollback = fail_read = 0;
    for (i = 0; i < 4; ++i) {
        a.micpga[i].found = a.micpga[i].writable = 1;
        a.micpga[i].id.numid = i + 1;
        a.micpga[i].info.type = SNDRV_CTL_ELEM_TYPE_INTEGER;
        a.micpga[i].info.count = 2;
        a.micpga[i].info.access = SNDRV_CTL_ELEM_ACCESS_READ | SNDRV_CTL_ELEM_ACCESS_WRITE;
        a.micpga[i].info.value.integer.min = 0;
        a.micpga[i].info.value.integer.max = 80;
        values[i][0] = 40 + i; values[i][1] = 50 + i;
    }
    return a;
}
