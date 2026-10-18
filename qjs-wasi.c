/*
 * QuickJS command line interpreter for wasm32-wasi
 *
 * Copyright (c) 2017-2021 Fabrice Bellard
 * Copyright (c) 2017-2021 Charlie Gordon
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
/*
 * qjs.c links quickjs-libc.c, which needs dlopen(), popen(), fork(),
 * pthread_create(), <termios.h> and <sys/wait.h>. wasi-sdk provides none of
 * them, so this is a separate entry point that links the engine alone. It
 * evaluates one script file and gives it print(), console.log(), scriptArgs
 * and cpuTime(); the std and os modules and Atomics are absent.
 *
 * print(), console.log() and scriptArgs are transcribed from quickjs-libc.c
 * (js_print, js_console_log, js_std_add_helpers) so that output and argument
 * indices match the native qjs binary, which is the baseline this build is
 * measured against. Re-check them when the upstream versions change.
 *
 * cpuTime() is not upstream: qjs.c defines the same global, so that a
 * benchmark times itself on one clock under both builds. Under a runtime with
 * no process CPU-time clock it returns elapsed time instead.
 */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <wasi/api.h>

#include "quickjs.h"

static void print_value_write(void *opaque, const char *buf, size_t len)
{
    fwrite(buf, 1, len, (FILE *)opaque);
}

static JSValue js_print(JSContext *ctx, JSValueConst this_val,
                        int argc, JSValueConst *argv)
{
    int i;
    JSValueConst v;

    for(i = 0; i < argc; i++) {
        if (i != 0)
            putchar(' ');
        v = argv[i];
        if (JS_IsString(v)) {
            const char *str;
            size_t len;
            str = JS_ToCStringLen(ctx, &len, v);
            if (!str)
                return JS_EXCEPTION;
            fwrite(str, 1, len, stdout);
            JS_FreeCString(ctx, str);
        } else {
            JS_PrintValue(ctx, print_value_write, stdout, v, NULL);
        }
    }
    putchar('\n');
    return JS_UNDEFINED;
}

static JSValue js_console_log(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    JSValue ret;
    ret = js_print(ctx, this_val, argc, argv);
    fflush(stdout);
    return ret;
}

/* The CPU time the process has used, in seconds, as Lua's os.clock() gives
   it. wasi-libc's clock() reads the monotonic clock, which also counts the time
   the process spends off the CPU, so the process CPU-time clock is read
   directly. A runtime that offers no such clock answers its id with an error
   (wasmtime does), and is read on the monotonic clock instead, whose readings
   are elapsed time; the first failure switches for the rest of the run, so
   that the readings one run takes are all of one clock. */
static __wasi_clockid_t cpu_time_clock = __WASI_CLOCKID_PROCESS_CPUTIME_ID;

static JSValue js_cpu_time(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    __wasi_timestamp_t t;

    if (__wasi_clock_time_get(cpu_time_clock, 1, &t) != 0) {
        if (cpu_time_clock == __WASI_CLOCKID_MONOTONIC)
            return JS_ThrowInternalError(ctx, "cannot read the monotonic clock");
        cpu_time_clock = __WASI_CLOCKID_MONOTONIC;
        if (__wasi_clock_time_get(cpu_time_clock, 1, &t) != 0)
            return JS_ThrowInternalError(ctx, "cannot read the process CPU-time clock "
                                         "or the monotonic clock");
    }
    return JS_NewFloat64(ctx, t / 1e9);
}

static void add_helpers(JSContext *ctx, int argc, char **argv)
{
    JSValue global_obj, console, args;
    int i;

    global_obj = JS_GetGlobalObject(ctx);

    console = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, console, "log",
                      JS_NewCFunction(ctx, js_console_log, "log", 1));
    JS_SetPropertyStr(ctx, global_obj, "console", console);

    args = JS_NewArray(ctx);
    for(i = 0; i < argc; i++) {
        JS_SetPropertyUint32(ctx, args, i, JS_NewString(ctx, argv[i]));
    }
    JS_SetPropertyStr(ctx, global_obj, "scriptArgs", args);

    JS_SetPropertyStr(ctx, global_obj, "print",
                      JS_NewCFunction(ctx, js_print, "print", 1));

    JS_SetPropertyStr(ctx, global_obj, "cpuTime",
                      JS_NewCFunction(ctx, js_cpu_time, "cpuTime", 0));

    JS_FreeValue(ctx, global_obj);
}

static void dump_error(JSContext *ctx)
{
    JSValue exception_val;

    exception_val = JS_GetException(ctx);
    JS_PrintValue(ctx, print_value_write, stderr, exception_val, NULL);
    fputc('\n', stderr);
    JS_FreeValue(ctx, exception_val);
}

static char *load_file(const char *filename, size_t *plen)
{
    FILE *f;
    char *buf;
    long len;

    f = fopen(filename, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) < 0)
        goto fail;
    len = ftell(f);
    if (len < 0)
        goto fail;
    if (fseek(f, 0, SEEK_SET) < 0)
        goto fail;
    buf = malloc(len + 1);
    if (!buf)
        goto fail;
    if (len > 0 && fread(buf, 1, len, f) != (size_t)len) {
        free(buf);
        goto fail;
    }
    buf[len] = '\0';
    fclose(f);
    *plen = len;
    return buf;
 fail:
    fclose(f);
    return NULL;
}

/* Kept below the linker's stack size (see the wasm target in the Makefile) so
   that runaway recursion raises a JS exception instead of writing past the
   bottom of the shadow stack. */
#define MAX_STACK_SIZE (4 * 1024 * 1024)

int main(int argc, char **argv)
{
    JSRuntime *rt;
    JSContext *ctx;
    JSValue val;
    char *buf;
    size_t buf_len;
    int ret;

    if (argc < 2) {
        fprintf(stderr, "usage: %s script.js [args...]\n", argv[0]);
        return 1;
    }

    buf = load_file(argv[1], &buf_len);
    if (!buf) {
        perror(argv[1]);
        return 1;
    }

    rt = JS_NewRuntime();
    if (!rt) {
        fprintf(stderr, "cannot allocate JS runtime\n");
        return 1;
    }
    JS_SetMaxStackSize(rt, MAX_STACK_SIZE);
    ctx = JS_NewContext(rt);
    if (!ctx) {
        fprintf(stderr, "cannot allocate JS context\n");
        return 1;
    }
    /* scriptArgs[0] is the script path, as in the native qjs binary */
    add_helpers(ctx, argc - 1, argv + 1);

    val = JS_Eval(ctx, buf, buf_len, argv[1], JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(val)) {
        dump_error(ctx);
        ret = 1;
    } else {
        ret = 0;
    }
    JS_FreeValue(ctx, val);
    free(buf);

    fflush(stdout);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return ret;
}
