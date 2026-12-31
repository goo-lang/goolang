// The executable: the object file, the runtime archive and the call of the linker.
#include "src/codegen/backend.h"
#include "src/codegen/backend_internal.h"

#include "diagnostic.h"
#include "goo_assert.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// Write <dir><rel> into buf. False, with a warning, when the path does not
// fit: a path cut short could name another file, so it is never used.
static bool archive_path_in(char* buf, size_t size, const char* dir, const char* rel) {
    int w = snprintf(buf, size, "%s%s", dir, rel);
    if (w < 0 || (size_t)w >= size) {
        diag_emit(DIAG_WARNING, (Position){0}, NULL, NULL,
                  "the runtime archive path is too long; trying the next location (set GOO_RUNTIME to override)");
        return false;
    }
    return true;
}

// Resolve an archive path independent of cwd so the compiler works when
// invoked from any directory. Order: $<env_name> -> <exe-dir>/../lib/<file> ->
// $GOOROOT/lib/<file> -> cwd-relative fallback. Returns a pointer into a static
// buffer (single-threaded codegen; not reentrant — acceptable here).
static const char* goo_archive_path(const char* env_name, const char* file_name) {
    static char buf[4096];
    char rel[256];
    const char* env = getenv(env_name);
    if (env && env[0] != '\0') { snprintf(buf, sizeof(buf), "%s", env); return buf; }
#ifdef __linux__
    // A path that does not fit is reported and falls back to the cwd-relative
    // archive; it is never used cut short (a wrong path could name another file).
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n >= (ssize_t)sizeof(exe) - 1) {
        diag_emit(DIAG_WARNING, (Position){0}, NULL, NULL,
                  "the executable path is too long to locate lib/%s; trying the working directory (set %s to override)",
                  file_name, env_name);
    } else if (n > 0) {
        exe[n] = '\0';
        char* slash = strrchr(exe, '/');        // dir-of-exe
        snprintf(rel, sizeof(rel), "/../lib/%s", file_name);
        if (slash) {
            *slash = '\0';
            if (archive_path_in(buf, sizeof(buf), exe, rel)) {
                struct stat st;
                if (stat(buf, &st) == 0) return buf; // exists relative to the binary
            }
        }
    }
#endif
    // GOOROOT comes after the executable's own directory: the archive must
    // match the compiler that is running, and GOOROOT can name an older
    // checkout. It serves a compiler that was copied away from its lib/.
    const char* root = getenv("GOOROOT");
    if (root && root[0] != '\0') {
        snprintf(rel, sizeof(rel), "/lib/%s", file_name);
        if (archive_path_in(buf, sizeof(buf), root, rel)) {
            struct stat st;
            if (stat(buf, &st) == 0) {
                return buf;
            }
        }
    }
    snprintf(buf, sizeof(buf), "lib/%s", file_name);  // fallback (repo-root cwd)
    return buf;
}

static const char* goo_runtime_archive_path(void) {
    return goo_archive_path("GOO_RUNTIME", "libgoo_runtime.a");
}

// The archive the program links: the simulator's under --sim, else the runtime.
static const char* goo_link_archive_path(const CodeGenerator* codegen) {
    return codegen->sim_link ? goo_archive_path("GOO_RUNTIME_SIM", "libgoo_runtime_sim.a")
                             : goo_runtime_archive_path();
}

// Join an argv vector with spaces for a human-readable link-failure message
// ONLY — the real link invocation below never goes through a shell (that's
// the whole point of fork+execvp over system()), so this has no
// quoting/injection exposure; it exists purely to keep the diagnostic as
// informative as the old system()-command string was. Returns NULL on
// allocation failure (caller degrades to a generic message).
static char* codegen_join_argv(char* const argv[]) {
    size_t len = 0;
    for (int i = 0; argv[i]; i++) len += strlen(argv[i]) + 1;
    if (len == 0) return NULL;
    char* out = malloc(len);
    if (!out) return NULL;
    out[0] = '\0';
    for (int i = 0; argv[i]; i++) {
        strcat(out, argv[i]);
        if (argv[i + 1]) strcat(out, " ");
    }
    return out;
}

char* backend_make_temp_file(const char* name_template, int suffix_length) {
    const char* dir = getenv("TMPDIR");
    if (!dir || (dir[0] == '\0')) {
        dir = "/tmp";
    }
    size_t size = strlen(dir) + strlen(name_template) + 2U; // the '/' and the terminator
    char* path = malloc(size);
    if (!path) {
        diag_emit(DIAG_ERROR, (Position){0}, NULL, NULL, "Out of memory");
        return NULL;
    }
    (void)snprintf(path, size, "%s/%s", dir, name_template);
    int fd = mkstemps(path, suffix_length);
    if (fd < 0) {
        diag_emit(DIAG_ERROR, (Position){0}, NULL, NULL, "cannot create temporary file %s: %s",
                  path, strerror(errno));
        free(path);
        return NULL;
    }
    (void)close(fd);
    return path;
}

#if LLVM_AVAILABLE
// Make the module and the target machine ready for the object file. False: a message was given.
static bool link_prepare_module(CodeGenerator* codegen) {
    backend_apply_sim_rename(codegen);

    // Verify module first
    if (!codegen_verify_module(codegen)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Module verification failed");
        return false;
    }
    // An import brings a whole package. Without -O, the machine code of its unused functions
    // took more than half of the compile time of a small program. --emit-llvm does not come
    // here, because the IR text of a build without -O shows the module as codegen made it.
    if (!codegen_remove_unused(codegen)) {
        return false;
    }

    if (!codegen->target_machine) {
        codegen->target_machine = backend_create_target_machine(codegen, backend_level(codegen->opt_level));
        if (!codegen->target_machine) {
            return false;
        }
    }
    return true;
}

// Write the object file. Returns its name, or NULL after a message. The caller owns the
// name and removes the file.
static char* link_emit_object(CodeGenerator* codegen) {
    // Defensive backstop: the verify of link_prepare_module already rejects any
    // verifier-visible IR, and only codegen_remove_unused changes the module
    // between there and here. Know its limits: LLVMVerifyModule accepts some
    // shapes that still crash SelectionDAG — the error-union-of-nullable
    // (!?T) module SIGILLs in llvm::EVT::getExtendedSizeInBits despite
    // verifying clean. That class is closed upstream by the type checker's
    // !?T rejection, not here.
    char* verify_error_message = NULL;
    if (LLVMVerifyModule(codegen->module, LLVMReturnStatusAction, &verify_error_message)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "internal compiler error: generated invalid IR (please report): %s",
                     verify_error_message);
        LLVMDisposeMessage(verify_error_message);
        return NULL;
    }
    if (verify_error_message) {
        LLVMDisposeMessage(verify_error_message);
    }

    // Not beside the output: NAME.o can be a file of the user.
    char* object_filename = backend_make_temp_file("goo-XXXXXX.o", 2);
    if (!object_filename) {
        return NULL;
    }
    char* error_message = NULL;
    if (LLVMTargetMachineEmitToFile(codegen->target_machine, codegen->module,
                                   object_filename, LLVMObjectFile, &error_message)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Failed to emit object file: %s", error_message);
        LLVMDisposeMessage(error_message);
        (void)remove(object_filename);
        free(object_filename);
        return NULL;
    }
    return object_filename;
}
#ifdef _WIN32
// No POSIX fork()/execvp() on Windows, and Windows is out of the v1 test
// surface (no CI runs it) — keep the original shell-based path here.
// False: a message was given.
static bool link_object(CodeGenerator* codegen, const char* filename, const char* object_filename) {
    char link_command[2048];
    snprintf(link_command, sizeof(link_command),
             "link.exe /OUT:%s %s %s /ENTRY:main /SUBSYSTEM:CONSOLE",
             filename, object_filename, goo_link_archive_path(codegen));
    int link_result = system(link_command);
    if (link_result != 0) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "Linking failed with command: %s", link_command);
        return false;
    }
    return true;
}
#else
// The command of the linker: the argument vector of execvp and the memory that it owns.
typedef struct {
    char** argv;
    size_t argn;
    char** lib_flags;
    size_t lib_count;
#ifdef __APPLE__
    char* triple;
    bool owns_triple;
#endif
} LinkCommand;

static void link_command_free(LinkCommand* command) {
    if (command->lib_flags) {
        for (size_t i = 0; i < command->lib_count; i++) {
            free(command->lib_flags[i]);
        }
    }
    free(command->lib_flags);
    free(command->argv);
#ifdef __APPLE__
    if (command->owns_triple) {
        LLVMDisposeMessage(command->triple);
    }
#endif
}

// Append one -l flag for each user library. False: out of memory.
static bool link_command_add_libs(LinkCommand* command, const CodeGenerator* codegen) {
    for (size_t i = 0; i < codegen->link_lib_count; i++) {
        size_t need = strlen("-l") + strlen(codegen->link_libs[i]) + 1;
        command->lib_flags[i] = malloc(need);
        if (!command->lib_flags[i]) {
            return false;
        }
        snprintf(command->lib_flags[i], need, "-l%s", codegen->link_libs[i]);
        command->argv[command->argn++] = command->lib_flags[i];
    }
    return true;
}

// Build the command in a zeroed struct. False: a message was given. The caller
// frees the command in both cases.
static bool link_command_build(LinkCommand* command, CodeGenerator* codegen,
                               const char* filename, char* object_filename) {
#ifdef __APPLE__
    const char* linker_name = "clang";
#else
    const char* linker_name = "gcc"; // Linux and generic Unix
#endif
    // --linker overrides the platform default. An instrumented
    // libgoo_runtime.a must be linked by the driver that owns the sanitizer
    // runtimes, and the gcc above cannot link them at all on some hosts
    // (.bazelrc records the measurement).
    if (codegen->linker) {
        linker_name = codegen->linker;
    }

#ifdef __APPLE__
    command->triple = codegen->target_triple;
    if (!command->triple) {
        command->triple = LLVMGetDefaultTargetTriple();
        command->owns_triple = true;
    }
#endif

    // argv layout: <linker> [-target <triple> | -no-pie] [<link-flag>]*
    // -o <exe> <obj> <archive> [-l<userlib>]* -lm -lpthread NULL. 9 fixed
    // non-NULL slots covers the larger (__APPLE__) branch with room to spare
    // on Linux; + one slot per user lib, + one per --link-flag, + the NULL
    // terminator. Both counts must be added here: this sizes the execvp
    // argv, so an omission is an overflow rather than a dropped flag.
    size_t fixed_slots = 9;
    size_t max_argv = fixed_slots + (size_t)codegen->link_lib_count
                    + (size_t)codegen->link_flag_count + 1U;
    command->argv = malloc(max_argv * sizeof(char*));
    // One spare slot, so lib_flags is never NULL after this check, even with
    // no -l flag: link_command_add_libs indexes it, and gcc -fanalyzer cannot
    // tie a NULL lib_flags to a zero link_lib_count read through codegen.
    command->lib_flags = calloc((size_t)codegen->link_lib_count + 1U, sizeof(char*));
    command->lib_count = codegen->link_lib_count;
    if (!command->argv || !command->lib_flags) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Memory allocation failed");
        return false;
    }

    command->argv[command->argn++] = (char*)linker_name;
#ifdef __APPLE__
    command->argv[command->argn++] = "-target";
    command->argv[command->argn++] = command->triple;
#else
    // -no-pie: the LLVM backend emits non-PIC objects (R_X86_64_32S relocs),
    // but distros like Ubuntu default gcc to -pie, which rejects them with
    // "relocation ... can not be used when making a PIE object".
    command->argv[command->argn++] = "-no-pie";
#endif
    // User link flags precede -o, so a later flag beats the default set
    // above (--link-flag=-pie against -no-pie, for one). These are borrowed
    // strings, so unlike lib_flags there is nothing here to free.
    for (size_t i = 0; i < codegen->link_flag_count; i++) {
        command->argv[command->argn++] = codegen->link_flags[i];
    }
    command->argv[command->argn++] = "-o";
    command->argv[command->argn++] = (char*)filename;
    command->argv[command->argn++] = object_filename;
    command->argv[command->argn++] = (char*)goo_link_archive_path(codegen);

    // User-requested libs (-l flags collected by the driver) land AFTER the
    // runtime archive and BEFORE -lm/-lpthread: user libs may depend on
    // nothing of ours, and this preserves the archive-before-defaults
    // ordering the -lm/-lpthread comment below documents (newer binutils
    // enforces it).
    if (!link_command_add_libs(command, codegen)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Memory allocation failed");
        return false;
    }

    // -lm/-lpthread must follow the archive (the runtime uses libm and
    // pthreads); newer binutils enforces this ordering and otherwise fails
    // with undefined references.
    command->argv[command->argn++] = "-lm";
    command->argv[command->argn++] = "-lpthread";
    // max_argv above is counted by hand; a slot it missed would write past
    // the allocation here.
    GOO_ASSERT(command->argn < max_argv);
    command->argv[command->argn] = NULL;
    return true;
}

// The close-on-exec pipe tells an exec failure apart from a linker that ran and
// failed: a successful execvp closes it unwritten, a failed one writes errno.
// Without it a missing gcc reads as "Linking failed with command: ...", which
// never says what is missing. If the pipe cannot be made, the link still runs
// and only that distinction is lost.
// Every use of fds is guarded by is_open, not by the descriptors' values: gcc's
// analyzer follows the flag, but cannot tell that a successful pipe() leaves
// both descriptors non-negative.
typedef struct {
    int fds[2];
    bool is_open;
} ExecPipe;

static void link_open_exec_pipe(ExecPipe* report) {
    report->is_open = (pipe(report->fds) == 0);
    GOO_ASSERT(!report->is_open || ((report->fds[0] >= 0) && (report->fds[1] >= 0)));
    if (report->is_open) {
        (void)fcntl(report->fds[1], F_SETFD, FD_CLOEXEC);
    }
}

// The child: replace this process image with the linker. execvp only returns
// on failure (e.g. linker not on PATH).
[[noreturn]] static void link_exec_child(char* const argv[], const ExecPipe* report) {
    if (report->is_open) {
        (void)close(report->fds[0]);
    }
    execvp(argv[0], argv);
    if (report->is_open) {
        // Report errno, then close the pipe before leaving. A report that
        // did not go through exits 126, so the parent falls back to the
        // generic message rather than a guessed cause.
        int exec_errno = errno;
        ssize_t sent = write(report->fds[1], &exec_errno, sizeof exec_errno);
        (void)close(report->fds[1]);
        _exit((sent == (ssize_t)sizeof exec_errno) ? 127 : 126);
    }
    _exit(127);
}

// The parent's read end sees either EOF (the linker started) or the child's
// errno (it never did). Returns that errno, or 0.
static int link_read_exec_errno(const ExecPipe* report) {
    int exec_errno = 0;
    if (report->is_open) {
        (void)close(report->fds[1]);
        ssize_t got = read(report->fds[0], &exec_errno, sizeof exec_errno);
        while ((got < 0) && backend_interrupted_by_signal()) {
            got = read(report->fds[0], &exec_errno, sizeof exec_errno);
        }
        if (got != (ssize_t)sizeof exec_errno) {
            exec_errno = 0;
        }
        (void)close(report->fds[0]);
    }
    return exec_errno;
}

// Wait for the linker. True unless it exited with status 0.
static bool link_wait_failed(pid_t link_pid) {
    int link_status = 0;
    pid_t waited;
    // EINTR retry: a caught signal interrupting waitpid must not be
    // misread as a failed link.
    do {
        waited = waitpid(link_pid, &link_status, 0);
    } while ((waited < 0) && backend_interrupted_by_signal());
    if (waited < 0) {
        return true;
    }
    return !(WIFEXITED(link_status) && WEXITSTATUS(link_status) == 0);
}

// Say why the link failed. exec_errno is 0 if the linker started.
static void link_report_failure(CodeGenerator* codegen, char* const argv[], int exec_errno) {
    // One ENOENT test for both branches below: cppcheck reports each use of
    // the macro as a misra-config gap.
    bool exec_not_found = (exec_errno == ENOENT);
    if (exec_not_found && (strchr(argv[0], '/') != NULL)
        && (access(argv[0], F_OK) == 0)) {
        // execvp also says ENOENT when the file exists but its #! interpreter
        // does not; for a path we can tell the two apart. A bare name found
        // on PATH with a missing interpreter still reads as not found.
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "cannot run linker '%s': its #! interpreter was not found", argv[0]);
    } else if (exec_not_found) {
        // ADR 0006: the C toolchain is a named prerequisite, so name it.
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "linker '%s' not found%s; install a C toolchain, or name one with --linker",
                     argv[0], (strchr(argv[0], '/') == NULL) ? " on PATH" : "");
    } else if (exec_errno != 0) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "cannot run linker '%s': %s", argv[0], strerror(exec_errno));
    } else {
        char* joined = codegen_join_argv(argv);
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "Linking failed with command: %s", joined ? joined : "(link command)");
        free(joined);
    }
}

// Run the linker in a child process. False: a message was given.
static bool link_run(CodeGenerator* codegen, char* const argv[]) {
    ExecPipe report = {.fds = {-1, -1}, .is_open = false};
    link_open_exec_pipe(&report);

    pid_t link_pid = fork();
    if (link_pid < 0) {
        int fork_errno = errno;
        if (report.is_open) {
            (void)close(report.fds[0]);
            (void)close(report.fds[1]);
        }
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "Failed to fork for linking: %s", strerror(fork_errno));
        return false;
    }

    if (link_pid == 0) {
        link_exec_child(argv, &report);
    }

    // Both other branches left: a failed fork returned, and the child execs
    // or _exits. Waiting on anything but a real child pid would be a bug.
    GOO_ASSERT(link_pid > 0);

    int exec_errno = link_read_exec_errno(&report);
    if (link_wait_failed(link_pid)) {
        link_report_failure(codegen, argv, exec_errno);
        return false;
    }
    return true;
}

// Link the object file to create the executable. False: a message was given.
//
// fork()+execvp() on an argv vector instead of system(link_command):
// system() shells the whole command through /bin/sh, which (a) forced a
// fixed 2048-byte buffer here and (b) word-splits any unquoted path
// component — an output path containing a space silently broke (e.g.
// `-o "build/dir with space/hello"` linked into three garbage argv
// words). execvp takes argv entries directly: no shell, no buffer
// limit, no quoting to get right. (P3.11)
static bool link_object(CodeGenerator* codegen, const char* filename, char* object_filename) {
    LinkCommand command = {0};
    bool linked = link_command_build(&command, codegen, filename, object_filename)
                  && link_run(codegen, command.argv);
    link_command_free(&command);
    return linked;
}
#endif

#endif

#if LLVM_AVAILABLE
// Can the linker create the output? Its own message comes with no "goo: error:", and only
// after the code generation. A file that exists is left to the linker, for example /dev/null
// in a directory that is not writable. False: a message was given.
static bool link_output_can_exist(CodeGenerator* codegen, const char* filename) {
    if (access(filename, F_OK) == 0) {
        return true;
    }
    char* dir = xstrdup(filename);
    char* slash = strrchr(dir, '/');
    if (slash) {
        slash[1] = '\0';
    }
    const bool writable = access(slash ? dir : ".", W_OK | X_OK) == 0;
    if (!writable) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "cannot write %s: %s", filename, strerror(errno));
    }
    free(dir);
    return writable;
}
#endif

int codegen_emit_executable(CodeGenerator* codegen, const char* filename) {
#if LLVM_AVAILABLE
    if (!codegen || !filename) {
        return 0;
    }
    if (!link_output_can_exist(codegen, filename)) {
        return 0;
    }
    if (!link_prepare_module(codegen)) {
        return 0;
    }
    char* object_filename = link_emit_object(codegen);
    if (!object_filename) {
        return 0;
    }

    bool linked = link_object(codegen, filename, object_filename);
    // Remove the object after a failure too: no stray object stays behind.
    remove(object_filename);
    free(object_filename);
    return linked ? 1 : 0;
#else
    return 0;
#endif
}
