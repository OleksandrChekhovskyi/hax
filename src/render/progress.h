/* SPDX-License-Identifier: MIT */
#ifndef HAX_RENDER_PROGRESS_H
#define HAX_RENDER_PROGRESS_H

/* Render a single-line progress bar to stdout, without a trailing newline. `frac` is clamped to
 * [0,1] and rounded to whole cells of the `width`-cell bar. Fill and track differ by glyph density
 * (full vs light-shade block; '#'/'-' without UTF-8), dimmed on a terminal so the bar recedes
 * behind conversation text. */
void progress_bar_print(double frac, int width);

#endif /* HAX_RENDER_PROGRESS_H */
