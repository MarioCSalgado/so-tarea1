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

// --- Señales (solo shell) ---
static void on_sigint(int sig) {
    (void)sig;
    const char msg[] = "\nInterrupción capturada. No se cierra la shell.\n";
    // write es async-signal-safe
    write(STDERR_FILENO, msg, sizeof msg - 1);
}

// Estructura para un comando (argv NULL-terminated)
typedef struct {
    char *argv[MAX_TOKENS];
} Command;

// Trim de fin de línea (\n) si existe
static void chomp(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    if (n && s[n-1] == '\n') s[n-1] = '\0';
}

// Tokeniza por espacios (maneja múltiples espacios/tabs).
// Devuelve número de tokens en tokens[].
static int tokenize(char *line, char *tokens[], int max_tokens) {
    int ntok = 0;
    char *save = NULL;
    for (char *p = strtok_r(line, " \t", &save);
         p && ntok < max_tokens - 1;
         p = strtok_r(NULL, " \t", &save)) {
        tokens[ntok++] = p;
    }
    tokens[ntok] = NULL;
    return ntok;
}

// Separa tokens en comandos por '|'. Devuelve N.
// Llena cmds[0..N-1] con argv terminados en NULL.
// También detecta redirección '>' en el **último** comando.
// Si hay redirección, *out_redir_file apunta al nombre de archivo (puede ser NULL si no hay).
// Retorna -1 ante error de sintaxis.
static int parse_pipeline(char *tokens[], int ntok,
                          Command cmds[], int max_cmds,
                          char **out_redir_file) {
    *out_redir_file = NULL;

    if (ntok == 0) return 0;

    int cmd_idx = 0;
    int arg_idx = 0;
    memset(cmds, 0, sizeof(Command) * max_cmds);

    for (int i = 0; i < ntok; ++i) {
        if (strcmp(tokens[i], "|") == 0) {
            // Fin del comando actual
            if (arg_idx == 0) return -1; // '|' sin comando previo
            cmds[cmd_idx].argv[arg_idx] = NULL;
            cmd_idx++;
            if (cmd_idx >= max_cmds) return -1;
            arg_idx = 0;
        } else {
            cmds[cmd_idx].argv[arg_idx++] = tokens[i];
            if (arg_idx >= MAX_TOKENS - 1) return -1;
        }
    }
    // Cierra último comando
    if (arg_idx == 0) return -1; // línea terminada en '|' → error
    cmds[cmd_idx].argv[arg_idx] = NULL;
    int N = cmd_idx + 1;

    // Manejo de '>' **solo** en el último comando
    // Buscamos '>' dentro de cmds[N-1]
    int last_len = 0;
    while (cmds[N-1].argv[last_len]) last_len++;

    for (int i = 0; i < last_len; ++i) {
        if (strcmp(cmds[N-1].argv[i], ">") == 0) {
            if (*out_redir_file != NULL) {
                // más de una redirección
                return -1;
            }
            if (i + 1 >= last_len) {
                // '>' sin archivo
                return -1;
            }
            *out_redir_file = cmds[N-1].argv[i + 1];

            // Elimina '>' y archivo del argv del último comando
            cmds[N-1].argv[i] = NULL;
            // compactar no es necesario: todo lo que sigue tras NULL se ignora por execvp
            break;
        }
    }

    // Verificamos que ningún comando tenga argv vacío
    for (int k = 0; k < N; ++k) {
        if (cmds[k].argv[0] == NULL) return -1;
        // Además, prohibimos '>' en comandos que no sean el último
        for (int j = 0; cmds[k].argv[j]; ++j) {
            if (strcmp(cmds[k].argv[j], ">") == 0) return -1;
        }
    }

    return N;
}

int main(void) {
    // Instala sigaction para SIGINT en la shell
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sa.sa_flags = SA_RESTART; // reintenta syscalls bloqueantes como fgets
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

        // Lectura
        if (!fgets(line, sizeof line, stdin)) {
            // EOF (Ctrl+D) o error
            putchar('\n');
            break;
        }
        chomp(line);
        if (line[0] == '\0') continue; // línea vacía

        // Copia de trabajo (tokenize modifica)
        char work[MAX_LINE];
        strncpy(work, line, sizeof work);
        work[sizeof work - 1] = '\0';

        // Tokenizar
        char *tokens[MAX_TOKENS];
        int ntok = tokenize(work, tokens, MAX_TOKENS);
        if (ntok == 0) continue;

        // Builtin: exit
        if (strcmp(tokens[0], "exit") == 0) {
            // admite "exit" con o sin args, ignora el resto
            break;
        }

        // Parse pipeline + redirección
        Command cmds[MAX_CMDS];
        char *redir_file = NULL;
        int N = parse_pipeline(tokens, ntok, cmds, MAX_CMDS, &redir_file);
        if (N < 0) {
            fprintf(stderr, "Error de sintaxis.\n");
            continue;
        }

        // Si hay redirección, la aplicamos al **último** comando
        int out_fd = -1;
        if (redir_file) {
            out_fd = open(redir_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd == -1) {
                perror("open redirección");
                continue;
            }
        }

        // Crear pipeline
        int prev_read = -1;  // extremo de lectura del pipe previo
        pid_t pids[MAX_CMDS];
        int npids = 0;
        int last_status = 0;

        for (int k = 0; k < N; ++k) {
            int fds[2] = {-1, -1};

            if (k < N - 1) {
                if (pipe(fds) == -1) {
                    perror("pipe");
                    // Cerrar prev_read si estaba abierto
                    if (prev_read != -1) close(prev_read);
                    // Cerrar archivo de redirección si abierto
                    if (out_fd != -1) { close(out_fd); out_fd = -1; }
                    // Esperar a los ya lanzados
                    for (int t = 0; t < npids; ++t) waitpid(pids[t], NULL, 0);
                    goto next_iter;
                }
            }

            pid_t pid = fork();
            if (pid == -1) {
                perror("fork");
                // Limpieza
                if (prev_read != -1) close(prev_read);
                if (k < N - 1) { close(fds[0]); close(fds[1]); }
                if (out_fd != -1) { close(out_fd); out_fd = -1; }
                for (int t = 0; t < npids; ++t) waitpid(pids[t], NULL, 0);
                goto next_iter;
            }

            if (pid == 0) {
                // --- Hijo ---
                // Restaurar SIGINT por defecto en hijos:
                struct sigaction child_sa;
                memset(&child_sa, 0, sizeof child_sa);
                child_sa.sa_handler = SIG_DFL;
                sigemptyset(&child_sa.sa_mask);
                sigaction(SIGINT, &child_sa, NULL);

                // STDIN desde pipe previo si aplica
                if (prev_read != -1) {
                    if (dup2(prev_read, STDIN_FILENO) == -1) {
                        perror("dup2 prev_read");
                        _exit(1);
                    }
                }

                // STDOUT hacia pipe siguiente si no es el último
                if (k < N - 1) {
                    close(fds[0]); // cierro lectura en este hijo
                    if (dup2(fds[1], STDOUT_FILENO) == -1) {
                        perror("dup2 pipe write");
                        _exit(1);
                    }
                    close(fds[1]);
                } else {
                    // Último: aplicar redirección si corresponde
                    if (out_fd != -1) {
                        if (dup2(out_fd, STDOUT_FILENO) == -1) {
                            perror("dup2 redirección");
                            _exit(1);
                        }
                        close(out_fd);
                    }
                }

                // Cierres extra
                if (prev_read != -1) close(prev_read);

                // Ejecutar
                execvp(cmds[k].argv[0], cmds[k].argv);
                perror("execvp");
                _exit(127);
            }

            // --- Padre ---
            pids[npids++] = pid;

            // Cierres en el padre
            if (prev_read != -1) {
                close(prev_read);
                prev_read = -1;
            }
            if (k < N - 1) {
                close(fds[1]);     // cerrar escritura del pipe actual
                prev_read = fds[0]; // conservar lectura para el próximo comando
            }
        }

        // El padre no usa el out_fd
        if (out_fd != -1) { close(out_fd); out_fd = -1; }

        // Esperar a todos los hijos; guardar status del último
        for (int t = 0; t < npids; ++t) {
            int status = 0;
            if (waitpid(pids[t], &status, 0) == -1) {
                perror("waitpid");
            }
            if (t == npids - 1) last_status = status;
        }

        // (Opcional) puedes usar last_status si quieres reflejar el exit code del último comando

    next_iter:
        ; // etiqueta vacía
    }

    return 0;
}
