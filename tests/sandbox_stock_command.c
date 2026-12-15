// SPDX-License-Identifier: GPL-2.0-only
#include <env.h>
#include <stdarg.h>
#include <stdio.h>
#include <vsprintf.h>

int fixture_stock_handoff(const char *fmt, ...)
{
	char command[128];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(command, sizeof(command), fmt, ap);
	va_end(ap);
	printf("STOCK HANDOFF command=%s args=%s\n", command, env_get("bootargs") ?: "");
	return 0;
}
