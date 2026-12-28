project('hax', 'c',
    version: '0.8.0',
    license: 'MIT',
    default_options: [
        'c_std=c11',
        'warning_level=3',
        'buildtype=debugoptimized',
        # Releases ship one static binary; the development presets select shared.
        'default_library=static',
    ],
)

# glibc hides POSIX 2008 interfaces until asked for them, while the BSD libcs expose POSIX by
# default and read these macros as a request to *hide* their own extensions, flock(2)'s LOCK_*
# constants among them. So ask only where the request is needed.
#
# _XOPEN_SOURCE=700 (SUSv4: POSIX 2008 + XSI) is what exposes realpath() on glibc; _POSIX_C_SOURCE
# alone doesn't.
if host_machine.system() == 'linux'
    add_project_arguments(
        '-D_POSIX_C_SOURCE=200809L',
        '-D_XOPEN_SOURCE=700',
        language: 'c',
    )
endif

add_project_arguments(
    '-D_DARWIN_C_SOURCE',
    # Project headers go through -iquote, not -I, so `#include <foo.h>` always reaches a system
    # header rather than one of ours (under -I, a `src/util.h` would shadow macOS's <util.h>). The
    # `tests/` entry does the same for the test fixtures.
    '-iquote', meson.project_source_root() / 'src',
    '-iquote', meson.project_source_root() / 'tests',
    language: 'c',
)

# include_type system turns the dependencies' -I flags into -isystem, so clang-tidy doesn't report
# findings inside third-party headers (Homebrew installs them outside the default include path).
# >=7.66.0 for curl_multi_poll.
libcurl = dependency('libcurl', version: '>=7.66.0', include_type: 'system')
# >=2.13 for json_object_update_recursive.
jansson = dependency('jansson', version: '>=2.13', include_type: 'system')
threads = dependency('threads')

# FreeBSD resolves isfinite() to a libm symbol rather than a compiler builtin, so the math library
# must be linked there. Optional because platforms that fold libm into libc ship none.
libm = meson.get_compiler('c').find_library('m', required: false)

fs = import('fs')

# The version baked into the binary. `--always` keeps pre-tag checkouts building (bare commit
# hash); the fallback covers builds without git, such as dist tarballs, and must match the tag
# scheme's leading "v".
#
# Describe only our own repository: otherwise git walks up and describes whatever encloses an
# extracted tarball. vcs_tag falls back when the command fails, not when it succeeds against the
# wrong repository, so a missing repository must select the fallback by failing. Test existence
# rather than is_dir(): `.git` is a file in a worktree or submodule.
if fs.exists('.git')
    describe = ['git', 'describe', '--tags', '--always', '--dirty=+']
else
    describe = ['false']
endif

version_h = vcs_tag(
    command: describe,
    input: 'src/version.h.in',
    output: 'version.h',
    fallback: 'v' + meson.project_version(),
)

# Production sources, grouped by subdirectory and sorted within each group. `main.c` is left out on
# purpose: it lives only in the `hax` executable, so test binaries, which bring their own `main`,
# can link the same objects through `hax_lib` without colliding.
sources = files(
    'src/agent.c',
    'src/agent_core.c',
    'src/agent_dispatch.c',
    'src/agent_env.c',
    'src/agent_loop.c',
    'src/agent_stats.c',
    'src/agent_stream.c',
    'src/agent_tool.c',
    'src/agent_usage.c',
    'src/banner.c',
    'src/buf.c',
    'src/busy.c',
    'src/catalog.c',
    'src/cli.c',
    'src/compact.c',
    'src/compact_text.c',
    'src/config.c',
    'src/cred_store.c',
    'src/diag.c',
    'src/effort.c',
    'src/file_mention.c',
    'src/history.c',
    'src/item.c',
    'src/md_cli.c',
    'src/model_meta.c',
    'src/model_sort.c',
    'src/oneshot.c',
    'src/paste_image.c',
    'src/provider.c',
    'src/select.c',
    'src/session.c',
    'src/session_picker.c',
    'src/session_prune.c',
    'src/slash.c',
    'src/tool_schema.c',
    'src/trace.c',
    'src/transcript.c',
    'src/turn.c',
    'src/xalloc.c',

    'src/commands/login.c',
    'src/commands/session_cmd.c',
    'src/commands/tasks.c',
    'src/commands/usage.c',

    'src/providers/anthropic_body.c',
    'src/providers/anthropic_events.c',
    'src/providers/anthropic_models.c',
    'src/providers/chat_body.c',
    'src/providers/chat_events.c',
    'src/providers/codex.c',
    'src/providers/codex_auth.c',
    'src/providers/codex_login.c',
    'src/providers/codex_settings.c',
    'src/providers/copilot.c',
    'src/providers/deepseek.c',
    'src/providers/provider_config.c',
    'src/providers/http_provider.c',
    'src/providers/llamacpp.c',
    'src/providers/mock.c',
    'src/providers/openai_models.c',
    'src/providers/opencode.c',
    'src/providers/openrouter.c',
    'src/providers/registry.c',
    'src/providers/responses_body.c',
    'src/providers/responses_events.c',
    'src/providers/stream_retry.c',
    'src/providers/usage_fetch.c',
    'src/providers/usage_render.c',
    'src/providers/wire.c',

    'src/render/ctrl_strip.c',
    'src/render/diff_color.c',
    'src/render/disp.c',
    'src/render/footer.c',
    'src/render/markdown.c',
    'src/render/markdown_link.c',
    'src/render/markdown_scan.c',
    'src/render/markdown_table.c',
    'src/render/markdown_wrap.c',
    'src/render/md_print.c',
    'src/render/progress.c',
    'src/render/render_ctx.c',
    'src/render/spinner.c',
    'src/render/tool_render.c',

    'src/system/bg_job.c',
    'src/system/browser.c',
    'src/system/clock.c',
    'src/system/fd.c',
    'src/system/fs.c',
    'src/system/git.c',
    'src/system/keepawake.c',
    'src/system/locale.c',
    'src/system/os.c',
    'src/system/path.c',
    'src/system/rand.c',
    'src/system/spawn.c',
    'src/system/tempfiles.c',

    'src/terminal/clipboard.c',
    'src/terminal/escape.c',
    'src/terminal/focus.c',
    'src/terminal/input.c',
    'src/terminal/input_core.c',
    'src/terminal/interrupt.c',
    'src/terminal/live_region.c',
    'src/terminal/notify.c',
    'src/terminal/pager.c',
    'src/terminal/picker.c',
    'src/terminal/picker_core.c',
    'src/terminal/sgr.c',
    'src/terminal/theme.c',
    'src/terminal/ui.c',
    'src/terminal/vt_resolve.c',
    'src/terminal/width.c',

    'src/text/base64.c',
    'src/text/completion.c',
    'src/text/diff.c',
    'src/text/display_safe.c',
    'src/text/fmt.c',
    'src/text/frontmatter.c',
    'src/text/json_scan.c',
    'src/text/placeholder.c',
    'src/text/sha256.c',
    'src/text/shell_quote.c',
    'src/text/trim.c',
    'src/text/url.c',
    'src/text/utf8.c',
    'src/text/utf8_sanitize.c',
    'src/text/width.c',

    'src/tools/bash.c',
    'src/tools/bash_cd_strip.c',
    'src/tools/bash_classify.c',
    'src/tools/bash_env.c',
    'src/tools/bash_output.c',
    'src/tools/bash_process.c',
    'src/tools/bash_shell.c',
    'src/tools/edit.c',
    'src/tools/image_sniff.c',
    'src/tools/output_cap.c',
    'src/tools/path_preprocess.c',
    'src/tools/read.c',
    'src/tools/task_registry.c',
    'src/tools/task_wait.c',
    'src/tools/write.c',

    'src/transport/api_error.c',
    'src/transport/ca.c',
    'src/transport/http.c',
    'src/transport/oauth.c',
    'src/transport/retry.c',
    'src/transport/sse.c',
)

# FreeBSD defines `environ` in each executable's startup code, so a shared library that reads it
# links only with undefined symbols allowed.
environ_lib_options = host_machine.system() == 'freebsd' ? ['b_lundef=false'] : []

shared = get_option('default_library') != 'static'

# An internal library without a stable interface, so a shared one installs into a directory of
# its own, which `hax` finds through its rpath.
hax_lib_dir = get_option('libdir') / 'hax'

# One library for the executable and every test, named apart from the `hax` executable so
# `meson compile -C build hax` stays unambiguous.
hax_lib = library('hax_lib',
    sources,
    version_h,
    dependencies: [libcurl, jansson, threads, libm],
    override_options: environ_lib_options,
    install: shared,
    install_dir: hax_lib_dir,
)

# Consumers' own sources (`main.c`, each test) need the dependencies' compile flags, which
# `link_with` doesn't carry. A static library already propagates the link flags, and repeating
# them makes every link warn about duplicate libraries; a shared one propagates none.
if not shared
    hax_lib_deps = [
        libcurl.partial_dependency(compile_args: true, includes: true),
        jansson.partial_dependency(compile_args: true, includes: true),
        threads.partial_dependency(compile_args: true, includes: true),
    ]
else
    hax_lib_deps = [libcurl, jansson, threads, libm]
endif
hax_dep = declare_dependency(link_with: hax_lib, dependencies: hax_lib_deps)

hax_exe = executable('hax',
    'src/main.c',
    dependencies: [hax_dep],
    install: true,
    install_rpath: shared ? get_option('prefix') / hax_lib_dir : '',
)

python = import('python').find_installation()

# Man pages rendered from docs/ by scripts/md2man.py, which owns the page list and checks this
# output list against it. meson itself runs on Python, so the pages cost no extra dependency.
custom_target('man',
    input: 'scripts/md2man.py',
    output: ['hax.1', 'hax-config.5', 'hax-sessions.5', 'hax-providers.7'],
    depend_files: files(
        'CHANGELOG.md',
        'docs/configuration.md',
        'docs/man/hax.1.md',
        'docs/providers.md',
        'docs/sessions.md',
        'docs/usage.md',
    ),
    command: [python, '@INPUT@', meson.project_version(), '@OUTPUT@'],
    build_by_default: true,
    install: true,
    install_dir: [
        get_option('mandir') / 'man1',
        get_option('mandir') / 'man5',
        get_option('mandir') / 'man5',
        get_option('mandir') / 'man7',
    ],
)

subdir('tests')
