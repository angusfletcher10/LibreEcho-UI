#ifndef MICD_CAPTURE_H
#define MICD_CAPTURE_H
#include <stdint.h>

typedef struct {
    int fd, pid;
} Capture;

int capture_start(Capture *c, const char *binary);
int capture_read(Capture *c, uint8_t *dest, int size);
void capture_stop(Capture *c);
int capture_permitted(void);
#endif
