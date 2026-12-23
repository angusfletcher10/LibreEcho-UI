#ifndef LE_AGENT_SESSION_H
#define LE_AGENT_SESSION_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

struct le_voice_pipeline;
/* Latest tracking session only. Caller owns the output buffer. */
int le_agent_conversation(char *out, size_t size);
/* Recent Live text is held separately in RAM and never enters the archive. */
int le_agent_transcript(const char *args, char *out, size_t size);
/* Borrows the subscribed wake connection until disconnect or shutdown. */
void le_agent_session(int events, const char *tracking, const char *led,
                      const char *curl_path, struct le_voice_pipeline *pipeline);

#ifdef __cplusplus
}
#endif
#endif
