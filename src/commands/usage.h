/* SPDX-License-Identifier: MIT */
#ifndef HAX_COMMANDS_USAGE_H
#define HAX_COMMANDS_USAGE_H

struct agent_state;
struct provider_def;

/* /usage: print the live provider's account usage report. */
void usage_command(struct agent_state *state);

/* --usage: print the report of `def`'s provider or, when NULL, of every available provider that
 * has one, continuing past failures. Returns the exit status: 0 when every report printed. */
int usage_cli_run(const struct provider_def *def);

#endif /* HAX_COMMANDS_USAGE_H */
