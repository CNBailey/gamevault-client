/* Kids mode: only games rated up to an age are offered, locked with a PIN. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "http_server.h"

/* 0 when Kids mode is off, else the age limit (3..18). */
int kids_age(void);
/* True when a game rated `min_age` (-1: no rating) may be downloaded. */
bool kids_allows(int min_age);
/* Checks a PIN, or a 6-digit reset code from the GameVault server. Counts wrong tries. */
bool kids_unlock(const char *pin_or_code, char *err, size_t errlen);
/* GET/POST /api/kids and POST /api/kids/check. Returns true when it answered. */
bool kids_api(const http_req_t *req, http_res_t *res);
