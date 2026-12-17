/* MIT; real native request dispatch with ioctl/process effects intercepted. */
#define open test_open
#define fork test_fork
#define kill test_kill
#define waitpid test_waitpid
#define GAIN_FIXTURE_EMBEDDED
#include "test_microphone_gain.c"
#undef open
#undef fork
#undef kill
#undef waitpid
int test_open(const char *path, int flags, ...) { (void)path; assert(!(flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC))); return -1; }
pid_t test_fork(void) { assert(0); return -1; }
int test_kill(pid_t p, int s) { (void)p; (void)s; assert(0); return -1; }
pid_t test_waitpid(pid_t p, int *s, int o) { (void)p; (void)s; (void)o; assert(0); return -1; }
void le_log(enum le_log_level level, const char *fmt, ...) { (void)level; (void)fmt; }
void le_log_perror(enum le_log_level level, const char *fmt, ...) { (void)level; (void)fmt; }
struct le_adapter *le_adapter_connect(const char *s, int t) { (void)s; (void)t; assert(0); return NULL; }
int le_adapter_call(struct le_adapter *a, const char *s, const char *j, char *o, size_t n) { (void)a; (void)s; (void)j; (void)o; (void)n; assert(0); return -1; }
void le_adapter_close(struct le_adapter *a) { (void)a; assert(0); }
