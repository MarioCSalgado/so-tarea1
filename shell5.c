// shell.c
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <time.h>

#define MAX_LINE     4096
#define MAX_TOKENS    256
#define MAX_CMDS       64

// ---------------- Señales (solo shell) ----------------
static void on_sigint(int sig) {
    (void)sig;
    const char msg[] = "\nInterrupción capturada. No se cierra la shell.\n";
    write(STDERR_FILENO, msg, sizeof msg - 1); // async-signal-safe
}

// ---------------- Utilidades ----------------
static void chomp(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    if (n && s[n-1] == '\n') s[n-1] = '\0';
}

// Tokenizador in-place que respeta "..." y '...'.
// Quita comillas externas y no corta por espacios dentro de ellas.
static int tokenize_quoted_inplace(char *line, char *tokens[], int max_tokens) {
    int ntok = 0;
    char *p = line;

    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (ntok >= max_tokens - 1) break;

        if (*p == '"' || *p == '\'') {
            char q = *p++;
            char *start = p;
            while (*p && *p != q) p++;
            if (*p == q) { *p = '\0'; tokens[ntok++] = start; p++; }
            else { tokens[ntok++] = start; break; } // comilla no cerrada
        } else {
            char *start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '"' && *p != '\'') p++;
            char save = *p; *p = '\0';
            tokens[ntok++] = start;
            if (save == '"' || save == '\'') *p = save;
            else if (save == '\0') break;
            else p++;
        }
    }
    tokens[ntok] = NULL;
    return ntok;
}

// ---------------- miprof ----------------
static double tv_to_s(struct timeval tv) {
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}
static double ts_diff_s(struct timespec a, struct timespec b) {
    return (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
}

// Une argv en una sola línea (para guardar el comando en ejecsave)
static void join_argv(char *buf, size_t cap, char *const argv[]) {
    buf[0] = '\0';
    size_t used = 0;
    for (int i = 0; argv[i]; ++i) {
        int n = snprintf(buf + used, cap - used, "%s%s", (i ? " " : ""), argv[i]);
        if (n < 0) break;
        if ((size_t)n >= cap - used) { buf[cap - 1] = '\0'; break; }
        used += (size_t)n;
    }
}

static int run_miprof(int mode, const char *savefile, int maxsec, char *const argv[]) {
    // mode: 0=ejec, 1=ejecsave, 2=maxtiempo
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pid_t pid = fork();
    if (pid == -1) { perror("fork"); return 1; }

    if (pid == 0) {
        setpgid(0, 0);                // su propio grupo para poder matar todo
        execvp(argv[0], argv);
        perror("execvp");
        _exit(127);
    }
    // Padre: intenta fijar el PGID (por si el hijo corre muy rápido)
    (void)setpgid(pid, pid);

    struct rusage ru;
    int status = 0, timed_out = 0, got_rusage = 0;

    for (;;) {
        pid_t w = wait4(pid, &status, WNOHANG, &ru);
        if (w == -1) { if (errno == EINTR) continue; perror("wait4"); break; }
        if (w > 0) { got_rusage = 1; break; }

        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (mode == 2 && ts_diff_s(t0, t1) >= (double)maxsec) {
            timed_out = 1;
            killpg(pid, SIGKILL);
            wait4(pid, &status, 0, &ru); // recoger rusage final
            got_rusage = 1;
            break;
        }
        struct timespec sl = {0, 10 * 1000 * 1000}; // 10 ms
        nanosleep(&sl, NULL);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double real_s = ts_diff_s(t0, t1);
    double user_s = got_rusage ? tv_to_s(ru.ru_utime) : 0.0;
    double sys_s  = got_rusage ? tv_to_s(ru.ru_stime) : 0.0;
    long   maxrss = got_rusage ? ru.ru_maxrss : 0; // KB (Linux)

    char buf[512];
    int n = snprintf(buf, sizeof buf,
        "real=%.6fs user=%.6fs sys=%.6fs maxrss=%ld KB%s\n",
        real_s, user_s, sys_s, maxrss, timed_out ? " (TIMEOUT)" : "");
    write(STDOUT_FILENO, buf, n);

    // Guardar comando + métricas en ejecsave
    if (mode == 1 && savefile) {
        int fd = open(savefile, O_WRONLY|O_CREAT|O_APPEND, 0644);
        if (fd == -1) perror("open ejecsave");
        else {
            char cmdline[1024];
            join_argv(cmdline, sizeof cmdline, argv);
            dprintf(fd, "cmd: %s\n", cmdline);
            write(fd, buf, n);
            close(fd);
        }
    }

    if (timed_out) return 124;
    if (WIFEXITED(status))   return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 0;
}

// ---------------- Modelo de comando ----------------
typedef struct {
    char *argv[MAX_TOKENS];  // argv terminado en NULL
    char *in_file;           // para '<'
    char *out_file;          // para '>'
} Command;

// Divide tokens en comandos por '|' y detecta '<' y '>' para cada uno.
static int parse_pipeline(char *tokens[], int ntok, Command cmds[], int max_cmds) {
    if (ntok == 0) return 0;
    memset(cmds, 0, sizeof(Command) * max_cmds);
    int cmd_idx = 0, arg_idx = 0;

    for (int i = 0; i < ntok; ++i) {
        char *t = tokens[i];

        if (strcmp(t, "|") == 0) {
            if (arg_idx == 0) return -1;              // '|' sin comando previo
            cmds[cmd_idx].argv[arg_idx] = NULL;
            cmd_idx++; if (cmd_idx >= max_cmds) return -1;
            arg_idx = 0;
            continue;
        }

        if (strcmp(t, "<") == 0 || strcmp(t, ">") == 0) {
            int is_in = (t[0] == '<');
            if (i + 1 >= ntok) return -1;             // falta archivo
            char *fname = tokens[++i];
            if (is_in) {
                if (cmds[cmd_idx].in_file)  return -1;
                cmds[cmd_idx].in_file = fname;
            } else {
                if (cmds[cmd_idx].out_file) return -1;
                cmds[cmd_idx].out_file = fname;
            }
            continue;
        }

        if (arg_idx >= MAX_TOKENS - 1) return -1;
        cmds[cmd_idx].argv[arg_idx++] = t;
    }

    if (arg_idx == 0) return -1;                       // termina en '|'
    cmds[cmd_idx].argv[arg_idx] = NULL;

    int N = cmd_idx + 1;
    for (int k = 0; k < N; ++k)
        if (!cmds[k].argv[0]) return -1;

    return N;
}

// ---------------- Programa principal ----------------
int main(void) {
    // SIGINT en la shell (no se cierra con Ctrl+C)
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sa.sa_flags   = SA_RESTART; // reintenta fgets tras SIGINT
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) == -1) { perror("sigaction"); return 1; }

    char line[MAX_LINE];

    for (;;) {
        printf("myShell> ");
        fflush(stdout);

        if (!fgets(line, sizeof line, stdin)) { putchar('\n'); break; } // EOF
        chomp(line);
        if (line[0] == '\0') continue;

        char work[MAX_LINE];
        strncpy(work, line, sizeof work);
        work[sizeof work - 1] = '\0';

        char *tokens[MAX_TOKENS];
        int ntok = tokenize_quoted_inplace(work, tokens, MAX_TOKENS);
        if (ntok == 0) continue;

        // Builtins sencillos
        if (strcmp(tokens[0], "exit") == 0) break;

        // --- Builtin: miprof ---
        if (strcmp(tokens[0], "miprof") == 0) {
            if (ntok >= 3 && strcmp(tokens[1], "ejec") == 0) {
                (void)run_miprof(0, NULL, 0, &tokens[2]);
                continue;
            }
            if (ntok >= 4 && strcmp(tokens[1], "ejecsave") == 0) {
                (void)run_miprof(1, tokens[2], 0, &tokens[3]);
                continue;
            }
            if (ntok >= 4 && strcmp(tokens[1], "maxtiempo") == 0) {
                int seg = atoi(tokens[2]);
                if (seg <= 0) { fprintf(stderr, "maxtiempo: segundos inválidos\n"); continue; }
                (void)run_miprof(2, NULL, seg, &tokens[3]);
                continue;
            }
            fprintf(stderr, "Uso: miprof ejec CMD... | miprof ejecsave ARCHIVO CMD... | miprof maxtiempo SEG CMD...\n");
            continue;
        }

        // Parsear pipeline + redirecciones
        Command cmds[MAX_CMDS];
        int N = parse_pipeline(tokens, ntok, cmds, MAX_CMDS);
        if (N < 0) { fprintf(stderr, "Error de sintaxis.\n"); continue; }

        // Crear pipeline
        int prev_read = -1;
        pid_t pids[MAX_CMDS];
        int npids = 0;

        for (int k = 0; k < N; ++k) {
            int fds[2] = {-1, -1};
            if (k < N - 1) {
                if (pipe(fds) == -1) {
                    perror("pipe");
                    if (prev_read != -1) close(prev_read);
                    for (int t = 0; t < npids; ++t) waitpid(pids[t], NULL, 0);
                    goto next_iter;
                }
            }

            pid_t pid = fork();
            if (pid == -1) {
                perror("fork");
                if (prev_read != -1) close(prev_read);
                if (k < N - 1) { close(fds[0]); close(fds[1]); }
                for (int t = 0; t < npids; ++t) waitpid(pids[t], NULL, 0);
                goto next_iter;
            }

            if (pid == 0) {
                // Hijo: SIGINT por defecto
                struct sigaction csa; memset(&csa, 0, sizeof csa);
                csa.sa_handler = SIG_DFL; sigemptyset(&csa.sa_mask);
                sigaction(SIGINT, &csa, NULL);

                // Entrada
                if (cmds[k].in_file) {
                    int fd_in = open(cmds[k].in_file, O_RDONLY);
                    if (fd_in == -1) { perror("open <"); _exit(1); }
                    if (dup2(fd_in, STDIN_FILENO) == -1) { perror("dup2 <"); _exit(1); }
                    close(fd_in);
                } else if (prev_read != -1) {
                    if (dup2(prev_read, STDIN_FILENO) == -1) { perror("dup2 prev_read"); _exit(1); }
                }

                // Salida
                if (cmds[k].out_file) {
                    int fd_out = open(cmds[k].out_file, O_WRONLY|O_CREAT|O_TRUNC, 0644);
                    if (fd_out == -1) { perror("open >"); _exit(1); }
                    if (dup2(fd_out, STDOUT_FILENO) == -1) { perror("dup2 >"); _exit(1); }
                    close(fd_out);
                } else if (k < N - 1) {
                    close(fds[0]);
                    if (dup2(fds[1], STDOUT_FILENO) == -1) { perror("dup2 pipe write"); _exit(1); }
                    close(fds[1]);
                }

                // Cierres sobrantes
                if (prev_read != -1) close(prev_read);
                if (k < N - 1) close(fds[0]);

                execvp(cmds[k].argv[0], cmds[k].argv);
                perror("execvp");
                _exit(127);
            }

            // Padre
            pids[npids++] = pid;
            if (prev_read != -1) { close(prev_read); prev_read = -1; }
            if (k < N - 1) {
                close(fds[1]);
                prev_read = fds[0];
            }
        }

        for (int t = 0; t < npids; ++t)
            if (waitpid(pids[t], NULL, 0) == -1) perror("waitpid");

    next_iter:
        ; // etiqueta vacía
    }
    return 0;
}
