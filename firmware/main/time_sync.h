#pragma once

#include <stdbool.h>
#include <time.h>

void time_sync_init(void);
void time_sync_start(void);
bool time_sync_is_valid(void);
