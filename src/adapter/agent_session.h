#ifndef LE_AGENT_SESSION_H
#define LE_AGENT_SESSION_H
#ifdef __cplusplus
extern "C" {
#endif

struct le_voice_pipeline;
/* Borrows the subscribed wake connection until disconnect or shutdown. */
void le_agent_session(int events, const char *tracking, const char *led,
                      const char *curl_path, struct le_voice_pipeline *pipeline);

#ifdef __cplusplus
}
#endif
#endif
