#pragma once

#include <stdbool.h>
#include "terminal.h"

void dcs_hook(struct terminal *term, uint8_t final);
void dcs_put(struct terminal *term, uint8_t c);
void dcs_unhook(struct terminal *term);

void apc_start(struct terminal *term);
void apc_put(struct terminal *term, uint8_t c);
void apc_put_bulk(struct terminal *term, const uint8_t *data, size_t len);
void apc_unhook(struct terminal *term);
