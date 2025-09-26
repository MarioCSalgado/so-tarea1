# Shell en C para Linux

Tarea 1 del curso **Sistemas Operativos** (Universidad de Concepción, 2025).

Una shell interactiva escrita en C sobre las llamadas al sistema de POSIX (`fork`, `execvp`, `pipe`, `dup2`, `wait4`, `sigaction`). Ejecuta comandos con pipes y redirecciones, no se cierra con `Ctrl+C` e incluye un comando propio, `miprof`, que mide el tiempo y la memoria que usa un proceso.

## Funcionalidades

- **Pipes** de cualquier largo: `ls -l | grep .c | wc -l`
- **Redirecciones** de entrada y salida: `sort < datos.txt > ordenado.txt`
- **Comillas** simples y dobles en los argumentos: `grep "hola mundo" archivo.txt`
- **Señales:** `Ctrl+C` interrumpe el comando en ejecución pero no cierra la shell
- **`exit`** para salir

### `miprof`: perfilador de procesos

| Uso | Qué hace |
|---|---|
| `miprof ejec CMD...` | Ejecuta el comando y muestra el tiempo real, el tiempo de usuario, el tiempo de sistema y el peak de memoria (`real=... user=... sys=... maxrss=... KB`) |
| `miprof ejecsave ARCHIVO CMD...` | Igual que `ejec`, y además guarda el comando y sus métricas en `ARCHIVO` |
| `miprof maxtiempo SEG CMD...` | Ejecuta el comando y lo termina (a él y a sus hijos) si supera `SEG` segundos |

## Compilar y ejecutar

```bash
gcc -Wall -O2 -o shell shell5.c
./shell
```

## Versiones

La tarea se desarrolló de forma incremental. `shell5.c` es la versión final.

| Archivo | Qué agrega |
|---|---|
| `shell.c` | Ejecución de comandos, redirección de salida (`>`) y un pipe simple |
| `shell2.c` | Pipes encadenados y manejo de señales (`Ctrl+C`) |
| `shell3.c` | Argumentos con comillas y redirección de entrada (`<`) |
| `shell4.c` | Comando `miprof` (`ejec`, `ejecsave` y `maxtiempo`) |
| `shell5.c` | Versión final: `ejecsave` también guarda el comando ejecutado y se mide bien la memoria de procesos muy cortos |
