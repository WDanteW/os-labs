#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum State { WAITING, RUNNING, DONE, FAILED, KILLED };

typedef struct {
    char *name;
    char *cmd;
    char *deps_raw;
    int *out;
    int nout, cap_out;
    int ndeps;
    int deps_done;
    enum State state;
    pid_t pid;
} Job;

static Job *jobs;
static int njobs, cap_jobs;

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p) { perror("strdup"); exit(1); }
    return p;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

static int find_job(const char *name) {
    for (int i = 0; i < njobs; i++)
        if (strcmp(jobs[i].name, name) == 0) return i;
    return -1;
}

static int add_job(const char *name) {
    if (njobs == cap_jobs) {
        cap_jobs = cap_jobs ? cap_jobs * 2 : 8;
        jobs = realloc(jobs, cap_jobs * sizeof(Job));
        if (!jobs) { perror("realloc"); exit(1); }
    }
    Job *j = &jobs[njobs];
    memset(j, 0, sizeof(*j));
    j->name = xstrdup(name);
    j->state = WAITING;
    return njobs++;
}

static void add_edge(int from, int to) {
    Job *f = &jobs[from];
    if (f->nout == f->cap_out) {
        f->cap_out = f->cap_out ? f->cap_out * 2 : 4;
        f->out = realloc(f->out, f->cap_out * sizeof(int));
        if (!f->out) { perror("realloc"); exit(1); }
    }
    f->out[f->nout++] = to;
    jobs[to].ndeps++;
}

static int parse_config(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "Не могу открыть %s: %s\n", path, strerror(errno)); return -1; }

    char line[4096];
    int cur = -1, lineno = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char *s = trim(line);
        if (*s == '\0' || *s == '#' || *s == ';') continue;

        if (*s == '[') {
            char *end = strchr(s, ']');
            if (!end) { fprintf(stderr, "Строка %d: нет закрывающей ']'\n", lineno); fclose(f); return -1; }
            *end = '\0';
            char *name = trim(s + 1);
            if (*name == '\0') { fprintf(stderr, "Строка %d: пустое имя джобы\n", lineno); fclose(f); return -1; }
            if (find_job(name) >= 0) { fprintf(stderr, "Строка %d: джоба '%s' определена дважды\n", lineno, name); fclose(f); return -1; }
            cur = add_job(name);
            continue;
        }

        char *eq = strchr(s, '=');
        if (!eq || cur < 0) { fprintf(stderr, "Строка %d: некорректная строка\n", lineno); fclose(f); return -1; }
        *eq = '\0';
        char *key = trim(s), *val = trim(eq + 1);
        if (strcmp(key, "cmd") == 0) {
            free(jobs[cur].cmd);
            jobs[cur].cmd = xstrdup(val);
        } else if (strcmp(key, "deps") == 0) {
            free(jobs[cur].deps_raw);
            jobs[cur].deps_raw = xstrdup(val);
        } else {
            fprintf(stderr, "Строка %d: неизвестный ключ '%s'\n", lineno, key);
            fclose(f);
            return -1;
        }
    }
    fclose(f);

    if (njobs == 0) { fprintf(stderr, "В конфиге нет ни одной джобы\n"); return -1; }

    for (int i = 0; i < njobs; i++) {
        if (!jobs[i].cmd || !*jobs[i].cmd) {
            fprintf(stderr, "У джобы '%s' не задан cmd\n", jobs[i].name);
            return -1;
        }
        if (!jobs[i].deps_raw) continue;
        char *copy = xstrdup(jobs[i].deps_raw), *save = NULL;
        for (char *tok = strtok_r(copy, ", \t", &save); tok; tok = strtok_r(NULL, ", \t", &save)) {
            int d = find_job(tok);
            if (d < 0) {
                fprintf(stderr, "Джоба '%s' зависит от неизвестной джобы '%s'\n", jobs[i].name, tok);
                free(copy);
                return -1;
            }
            add_edge(d, i);
        }
        free(copy);
    }
    return 0;
}

static int uf_find(int *p, int x) {
    while (p[x] != x) { p[x] = p[p[x]]; x = p[x]; }
    return x;
}

static int validate_dag(void) {
    int ok = 1;

    int starts = 0, ends = 0;
    for (int i = 0; i < njobs; i++) {
        if (jobs[i].ndeps == 0) starts++;
        if (jobs[i].nout == 0) ends++;
    }
    if (starts == 0) { fprintf(stderr, "Ошибка: нет стартовых джоб\n"); ok = 0; }
    if (ends == 0)   { fprintf(stderr, "Ошибка: нет завершающих джоб\n"); ok = 0; }

    int *indeg = malloc(njobs * sizeof(int));
    int *queue = malloc(njobs * sizeof(int));
    int head = 0, tail = 0, processed = 0;
    for (int i = 0; i < njobs; i++) {
        indeg[i] = jobs[i].ndeps;
        if (indeg[i] == 0) queue[tail++] = i;
    }
    while (head < tail) {
        int v = queue[head++];
        processed++;
        for (int k = 0; k < jobs[v].nout; k++)
            if (--indeg[jobs[v].out[k]] == 0) queue[tail++] = jobs[v].out[k];
    }
    if (processed != njobs) {
        fprintf(stderr, "Ошибка: в графе есть цикл. Джобы, участвующие в цикле или зависящие от него:");
        for (int i = 0; i < njobs; i++)
            if (indeg[i] > 0) fprintf(stderr, " %s", jobs[i].name);
        fprintf(stderr, "\n");
        ok = 0;
    }
    free(indeg);
    free(queue);

    int *parent = malloc(njobs * sizeof(int));
    for (int i = 0; i < njobs; i++) parent[i] = i;
    for (int i = 0; i < njobs; i++)
        for (int k = 0; k < jobs[i].nout; k++) {
            int a = uf_find(parent, i), b = uf_find(parent, jobs[i].out[k]);
            if (a != b) parent[a] = b;
        }
    int comps = 0;
    for (int i = 0; i < njobs; i++)
        if (uf_find(parent, i) == i) comps++;
    free(parent);
    if (comps != 1) {
        fprintf(stderr, "Ошибка: граф содержит %d компонент связности (должна быть 1)\n", comps);
        ok = 0;
    }
    return ok ? 0 : -1;
}

static int start_job(int i) {
    Job *j = &jobs[i];
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }
    if (pid == 0) {
        setpgid(0, 0);
        execl("/bin/sh", "sh", "-c", j->cmd, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    j->pid = pid;
    j->state = RUNNING;
    printf("[start]  %s (pid %d): %s\n", j->name, (int)pid, j->cmd);
    fflush(stdout);
    return 0;
}

static void abort_all(void) {
    int running = 0;
    for (int i = 0; i < njobs; i++)
        if (jobs[i].state == RUNNING) {
            kill(-jobs[i].pid, SIGKILL);
            running++;
        }
    while (running > 0) {
        int st;
        pid_t pid = waitpid(-1, &st, 0);
        if (pid < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < njobs; i++)
            if (jobs[i].pid == pid && jobs[i].state == RUNNING) {
                jobs[i].state = KILLED;
                printf("[killed] %s (pid %d)\n", jobs[i].name, (int)pid);
                running--;
            }
    }
}

static int run_dag(void) {
    int running = 0, finished = 0;

    for (int i = 0; i < njobs; i++)
        if (jobs[i].ndeps == 0) {
            if (start_job(i) < 0) { abort_all(); return -1; }
            running++;
        }

    while (running > 0) {
        int st;
        pid_t pid = waitpid(-1, &st, 0);
        if (pid < 0) { if (errno == EINTR) continue; perror("waitpid"); abort_all(); return -1; }

        int idx = -1;
        for (int i = 0; i < njobs; i++)
            if (jobs[i].state == RUNNING && jobs[i].pid == pid) { idx = i; break; }
        if (idx < 0) continue;
        running--;

        Job *j = &jobs[idx];
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            j->state = DONE;
            finished++;
            printf("[done]   %s\n", j->name);
            for (int k = 0; k < j->nout; k++) {
                Job *nx = &jobs[j->out[k]];
                if (++nx->deps_done == nx->ndeps) {
                    if (start_job(j->out[k]) < 0) { abort_all(); return -1; }
                    running++;
                }
            }
        } else {
            j->state = FAILED;
            if (WIFEXITED(st))
                printf("[FAIL]   %s завершилась с кодом %d\n", j->name, WEXITSTATUS(st));
            else
                printf("[FAIL]   %s убита сигналом %d\n", j->name, WTERMSIG(st));
            printf("Прерываю выполнение DAG'а...\n");
            abort_all();
            for (int i = 0; i < njobs; i++)
                if (jobs[i].state == WAITING)
                    printf("[skip]   %s не запускалась\n", jobs[i].name);
            return -1;
        }
        fflush(stdout);
    }
    printf("Все джобы (%d) выполнены успешно.\n", finished);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Использование: %s config.ini\n", argv[0]);
        return 2;
    }
    if (parse_config(argv[1]) < 0) return 2;
    if (validate_dag() < 0) return 2;
    printf("DAG корректен: %d джоб.\n", njobs);
    return run_dag() == 0 ? 0 : 1;
}