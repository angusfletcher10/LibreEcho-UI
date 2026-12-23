#pragma once

#include "agent_delegate.h"
#include "agent_fields.h"

#ifndef LE_AGENT_TOOLS
#define LE_AGENT_TOOLS "/data/libreecho/agentd/tools"
#endif

namespace live {
enum class Tool { Question, Unsupported, Timers, Alarms, Volume, Radio,
                  StartTimer, CancelTimer, StartAlarm, CancelAlarm,
                  PauseRadio, ResumeRadio, StopRadio, LightOn, LightOff };
enum class Owner { Timer, Audio, Radio };
struct TimerState {
    int count = 0, id = 0, seconds = 0;
};
struct RadioState {
    bool playing = false, paused = false;
};

// Local policy and verified service state. Model output can only select
// from the registered choices and is never passed to an owner as JSON.
bool permits(Tool tool);
bool changes_state(Tool tool);
bool capabilities(char *description, size_t capacity);
bool owner_call(Owner owner, const char *command, const char *args, char *data, size_t capacity,
                Task *write = nullptr, Tool tool = Tool::Unsupported);
bool next_timer(bool alarm, TimerState &state);
bool radio_status(RadioState &state);
bool read_tool(Tool tool, char (&reply)[MAX_REPLY]);
bool probability(Value field, double minimum);
bool choose_tool(Task &task, Tool &tool);
} // namespace live
