#pragma once
#include "agent_tools.h"

#ifndef LE_AGENT_OPERATIONS
#define LE_AGENT_OPERATIONS "/data/libreecho/agentd/operations"
#endif
#ifndef LE_AGENT_HOME
#define LE_AGENT_HOME "/data/libreecho/agentd/home.json"
#endif
#ifndef LE_AGENT_HOME_TOKEN
#define LE_AGENT_HOME_TOKEN "/data/libreecho/agentd/home.token"
#endif

namespace live {
enum class Day { Next, Today, Tomorrow };
struct Light {
    char alias[48]{}, entity[80]{};
};
struct Home {
    char origin[144]{};
    Light lights[8]{};
    size_t count = 0;
};
struct Action {
    Tool tool = Tool::Unsupported;
    int seconds = 0, hour = -1, minute = -1;
    Day day = Day::Next;
    char origin[144]{};
    Light target;
};

bool load_home(Home &out);
bool light_state(Task &task, const Action &action, bool &on);
bool light_command(Task &task, const Action &action);
bool propose(Task &task, Tool tool, Action &action);
void perform(Task &task, const Action &action);
} // namespace live
