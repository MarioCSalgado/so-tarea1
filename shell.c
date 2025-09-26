#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>

// Manejador de señal SIGINT
void sigint_handler(int sig) {
    printf("\nInterrupción capturada. No se cierra la shell.\n");
    // No terminamos el programa, simplemente lo ignoramos
}

int main() {
    signal(SIGINT, sigint_handler); // Captura la señal SIGINT y la asocia con la función sigint_handler
    char command[100];  // Para almacenar el comando ingresado por el usuario
    char *args[10];     // Para almacenar los argumentos del comando

    while (1) {  // Bucle principal de la shell
        printf("myShell> ");  // Muestra el prompt
        fgets(command, 100, stdin);  // Lee la entrada

        if (command[0] == '\n') {
            continue;  // Si se presiona "Enter" sin ningún comando, vuelve a mostrar el prompt
        }

        // Separar el comando de sus argumentos
        char *token = strtok(command, " \n");
        int i = 0;
        while (token != NULL) {
            args[i] = token;  // Guarda el argumento
            token = strtok(NULL, " \n");  // Obtiene el siguiente argumento
            i++;
        }
        args[i] = NULL;  // El último argumento debe ser NULL para execvp

        // Manejo de redirección de salida ">"
        int output_redirect = 0;
        char *output_file = NULL;

        // Buscar si el comando tiene redirección de salida
        for (int j = 0; j < i; j++) {
            if (strcmp(args[j], ">") == 0) {
                output_redirect = 1;
                output_file = args[j + 1];  // El archivo que sigue al ">"
                args[j] = NULL;  // Eliminar ">" de los argumentos
                break;
            }
        }

        // Si el comando es "exit", salimos de la shell
        if (strncmp(command, "exit", 4) == 0) {
            break;  // Sale del bucle y termina la shell
        }

        // Crear un proceso hijo para ejecutar el comando
        pid_t pid = fork();
        if (pid == 0) {
            // Proceso hijo

            // Si hay redirección de salida, abrimos el archivo
            if (output_redirect) {
                int fd = open(output_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);  // Abre el archivo para escribir
                if (fd == -1) {
                    perror("Error al abrir el archivo");
                    exit(1);
                }
                dup2(fd, STDOUT_FILENO);  // Redirige stdout al archivo
                close(fd);  // Cierra el archivo
            }

            execvp(args[0], args);  // Ejecuta el comando
            perror("Error al ejecutar el comando");  // Si execvp falla
            exit(1);  // Termina el hijo si execvp falla
        } else if (pid > 0) {
            // Proceso padre
            wait(NULL);  // Espera a que el hijo termine
        } else {
            // Error en fork()
            perror("Error en fork");
            exit(1);
        }

        // Implementación de pipes
        // Solo si hay más de un comando encadenado
        if (i > 2 && strcmp(args[1], "|") == 0) {
            int fds[2];  // Array para almacenar los descriptores del pipe (lectura y escritura)
            pipe(fds);  // Crea el pipe

            pid_t pid1 = fork();  // Crea un nuevo proceso para el primer comando
            if (pid1 == 0) {  // Proceso hijo para el primer comando
                close(fds[0]);  // Cierra el extremo de lectura del pipe en el primer hijo
                dup2(fds[1], STDOUT_FILENO);  // Redirige stdout al extremo de escritura del pipe
                close(fds[1]);
                execvp(args[0], args);  // Ejecuta el primer comando
                perror("Error al ejecutar el primer comando");
                exit(1);
            } else {
                pid_t pid2 = fork();  // Crea un segundo proceso para el segundo comando

                if (pid2 == 0) {  // Proceso hijo para el segundo comando
                    close(fds[1]);  // Cierra el extremo de escritura del pipe en el segundo hijo
                    dup2(fds[0], STDIN_FILENO);  // Redirige stdin al extremo de lectura del pipe
                    close(fds[0]);
                    execvp(args[2], args);  // Ejecuta el segundo comando
                    perror("Error al ejecutar el segundo comando");
                    exit(1);
                } else {
                    close(fds[0]);  // Cierra ambos extremos del pipe en el proceso padre
                    close(fds[1]);
                    wait(NULL);  // Espera a que los procesos hijos terminen
                    wait(NULL);
                }
            }
        }
    }

    return 0;
}
