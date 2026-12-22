#ifndef MICD_CAPTURE_H
#define MICD_CAPTURE_H
#include <stdint.h>

/* True only while both mute authorities report the microphone as live. */
bool capture_permitted();

/* tinycap as a child process. It never outlives this object. */
class Capture {
public:
    Capture() = default;
    Capture(const Capture &) = delete;
    Capture &operator=(const Capture &) = delete;
    ~Capture() { stop(); }
    int start(const char *binary);
    /* Returns the byte count, or -1 on a gap, the end of input or mute. */
    int read(uint8_t *dest, int size);
    void stop();
    bool running() const { return fd >= 0; }
    int descriptor() const { return fd; } /* for poll, -1 while stopped */
private:
    int fd = -1, pid = -1;
};
#endif
