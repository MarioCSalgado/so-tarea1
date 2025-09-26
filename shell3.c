// shell.c
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>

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
// Llena tokens[] con punteros dentro de 'line'. Devuelve ntok.
static int tokenize_quoted_inplace(char *line, char *tokens[], int max_tokens) {
    int ntok = 0;
    char *p = line;

    while (*p) {
        // saltar espacios
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') break;
        if (ntok >= max_tokens - 1) break;

        if (*p == '"' || *p == '\'') {
            char q = *p++;
            char *start = p;              // inicio real, sin comilla
            while (*p && *p != q) p++;
            if (*p == q) {                // comilla cerrada
                *p = '\0';
                tokens[ntok++] = start;
                p++;                      // saltar la comilla de cierre
            } else {                      // comilla sin cerrar: toma hasta fin
                tokens[ntok++] = start;
                break;
            }
        } else {
            char *start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '"' && *p != '\'') p++;
            char save = *p;
            *p = '\0';
            tokens[ntok++] = start;
            if (save == '"' || save == '\'') {
                *p = save;                // restaurar para que la próxima iteración vea la comilla
            } else if (save == '\0') {
                break;
            } else {
                p++;                      // era espacio/tab: avanza
            }
        }
    }
    tokens[ntok] = NULL;
    return ntok;
}

// ---------------- Modelo de comando ----------------
typedef struct {
    char *argv[MAX_TOKENS];  // argv terminado en NULL
    char *in_file;           // para '<'
    char *out_file;          // para '>'
} Command;

// Divide tokens en comandos por '|' y detecta '<' y '>' para cada uno.
// Retorna N (nro de comandos) o -1 si hay error de sintaxis.
static int parse_pipeline(char *tokens[], int ntok, Command cmds[], int max_cmds) {
    if (ntok == 0) return 0;

    memset(cmds, 0, sizeof(Command) * max_cmds);
    int cmd_idx = 0, arg_idx = 0;

    for (int i = 0; i < ntok; ++i) {
        char *t = tokens[i];

        if (strcmp(t, "|") == 0) {
            if (arg_idx == 0) return -1;              // '|' sin comando previo
            cmds[cmd_idx].argv[arg_idx] = NULL;
            cmd_idx++;
            if (cmd_idx >= max_cmds) return -1;
            arg_idx = 0;
            continue;
        }

        if (strcmp(t, "<") == 0 || strcmp(t, ">") == 0) {
            int is_in = (t[0] == '<');
            if (i + 1 >= ntok) return -1;             // falta archivo
            char *fname = tokens[++i];

            if (is_in) {
                if (cmds[cmd_idx].in_file) return -1; // duplicada
                cmds[cmd_idx].in_file = fname;
            } else {
                if (cmds[cmd_idx].out_file) return -1;// duplicada
                cmds[cmd_idx].out_file = fname;
            }
            continue;                                  // no se agregan a argv
        }

        if (arg_idx >= MAX_TOKENS - 1) return -1;
        cmds[cmd_idx].argv[arg_idx++] = t;
    }

    if (arg_idx == 0) return -1;                       // línea terminada en '|'
    cmds[cmd_idx].argv[arg_idx] = NULL;
    int N = cmd_idx + 1;

    for (int k = 0; k < N; ++k) {
        if (!cmds[k].argv[0]) return -1;
    }
    return N;
}

// ---------------- Programa principal ----------------
int main(void) {
    // SIGINT en la shell (no se cierra con Ctrl+C)
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sa.sa_flags = SA_RESTART;                 // reintenta fgets tras SIGINT
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) == -1) {
        perror("sigaction");
        return 1;
    }

    char line[MAX_LINE];

    for (;;) {
        // Prompt
        printf("myShell> ");
        fflush(stdout);

        // Leer
        if (!fgets(line, sizeof line, stdin)) {
            putchar('\n');                    // EOF/Ctrl+D
            break;
        }
        chomp(line);
        if (line[0] == '\0') continue;

        // Copia para tokenizar (tokenizador modifica)
        char work[MAX_LINE];
        strncpy(work, line, sizeof work);
        work[sizeof work - 1] = '\0';

        // Tokenizar (con comillas)
        char *tokens[MAX_TOKENS];
        int ntok = tokenize_quoted_inplace(work, tokens, MAX_TOKENS);
        if (ntok == 0) continue;

        // Builtin: exit
        if (strcmp(tokens[0], "exit") == 0) {
            break;
        }

        // Parsear pipeline + redirecciones por comando
        Command cmds[MAX_CMDS];
        int N = parse_pipeline(tokens, ntok, cmds, MAX_CMDS);
        if (N < 0) {
            fprintf(stderr, "Error de sintaxis.\n");
            continue;
        }

        // Crear pipeline
        int prev_read = -1;                   // extremo de lectura del pipe previo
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
                // ---------- Hijo ----------
                // Restaurar SIGINT por defecto (Ctrl+C mata al proceso en foreground)
                struct sigaction child_sa;
                memset(&child_sa, 0, sizeof child_sa);
                child_sa.sa_handler = SIG_DFL;
                sigemptyset(&child_sa.sa_mask);
                sigaction(SIGINT, &child_sa, NULL);

                // (1) Entrada: '<' tiene prioridad sobre pipe previo
                if (cmds[k].in_file) {
                    int fd_in = open(cmds[k].in_file, O_RDONLY);
                    if (fd_in == -1) { perror("open <"); _exit(1); }
                    if (dup2(fd_in, STDIN_FILENO) == -1) { perror("dup2 <"); _exit(1); }
                    close(fd_in);
                } else if (prev_read != -1) {
                    if (dup2(prev_read, STDIN_FILENO) == -1) { perror("dup2 prev_read"); _exit(1); }
                }

                // (2) Salida: '>' tiene prioridad sobre pipe siguiente
                if (cmds[k].out_file) {
                    int fd_out = open(cmds[k].out_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (fd_out == -1) { perror("open >"); _exit(1); }
                    if (dup2(fd_out, STDOUT_FILENO) == -1) { perror("dup2 >"); _exit(1); }
                    close(fd_out);
                } else if (k < N - 1) {
                    close(fds[0]); // el hijo no lee del pipe que él mismo escribe
                    if (dup2(fds[1], STDOUT_FILENO) == -1) { perror("dup2 pipe write"); _exit(1); }
                    close(fds[1]);
                }

                // Cierres sobrantes en hijo
                if (prev_read != -1) close(prev_read);
                if (k < N - 1) close(fds[0]);

                // Ejecutar
                execvp(cmds[k].argv[0], cmds[k].argv);
                perror("execvp");
                _exit(127);
            }

            // ---------- Padre ----------
            pids[npids++] = pid;

            // Cierres en el padre
            if (prev_read != -1) { close(prev_read); prev_read = -1; }
            if (k < N - 1) {
                close(fds[1]);       // el padre no escribe en el pipe del paso k
                prev_read = fds[0];  // conservar lectura para el siguiente comando
            }
        }

        // Esperar a todos los hijos
        for (int t = 0; t < npids; ++t) {
            if (waitpid(pids[t], NULL, 0) == -1) perror("waitpid");
        }

    next_iter:
        ; // etiqueta vacía
    }

    return 0;
}
