/* SPDX-License-Identifier: MIT */
#ifndef HAX_BUSY_H
#define HAX_BUSY_H

/* A spinner and an armed Esc watcher around a blocking fetch on the REPL foreground. The first Esc
 * cancels the fetch through busy_tick, and busy_end reports it so the caller can abandon the
 * command rather than fail. Both are no-ops without a TTY. */

struct busy;

/* Arm the Esc watcher and show a spinner with `label` if the wait outlasts a short grace period. */
struct busy *busy_begin(const char *label);

/* http_tick_cb that requests cancellation once Esc was pressed. `user` is unused. */
int busy_tick(void *user);

/* Hide the spinner, disarm the watcher, discarding input typed while armed, and free `b`. Returns 1
 * when Esc cancelled the window, after printing the "[interrupted]" marker straight to stdout, so
 * the caller prints nothing further; 0 otherwise. */
int busy_end(struct busy *b);

#endif /* HAX_BUSY_H */
