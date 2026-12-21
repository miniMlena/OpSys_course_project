#include "scheduler.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int log_event(const struct timespec *start, const char *event,
                     const Job *job, int running) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        perror("clock_gettime");
        return -1;
    }

    double elapsed = (double)(now.tv_sec - start->tv_sec) +
                     (double)(now.tv_nsec - start->tv_nsec) / 1e9;

    if (printf("[%8.3f s] %-6s %-20s pid=%ld running=%d\n",
               elapsed, event, job->id, (long)job->pid, running) < 0 ||
        fflush(stdout) == EOF) {
        perror("stdout");
        return -1;
    }
    return 0;
}

static int release_resource(Config *config, const Job *job) {
    if (job->semaphore_index >= 0) {
        if (sem_post(&config->semaphores[job->semaphore_index].value) < 0) {
            perror("sem_post");
            return -1;
        }
    }
    return 0;
}

static int cancel_jobs(Config *config) {
    int result = 0;

    for (int i = 0; i < config->job_count; ++i) {
        Job *job = &config->jobs[i];
        if (job->state == RUNNING) {
            if (kill(-job->pid, SIGKILL) < 0 && errno != ESRCH) {
                perror("kill process group");
                result = -1;
            }

            if (kill(job->pid, SIGKILL) < 0 && errno != ESRCH) {
                perror("kill child");
                result = -1;
            }
        }
    }

    for (int i = 0; i < config->job_count; ++i) {
        Job *job = &config->jobs[i];
        if (job->state == RUNNING) {
            int status;
            pid_t pid;
            do {
                pid = waitpid(job->pid, &status, 0);
            } while (pid < 0 && errno == EINTR);

            if (pid < 0) {
                perror("waitpid during cancellation");
                result = -1;
            }
            if (release_resource(config, job) < 0) {
                result = -1;
            }
            job->state = CANCELLED;
            fprintf(stderr, "CANCELLED %s (pid=%ld)\n",
                    job->id, (long)job->pid);
        } else if (job->state == PENDING) {
            job->state = CANCELLED;
            fprintf(stderr, "SKIPPED %s\n", job->id);
        }
    }
    return result;
}

static int cleanup_scheduler(Config *config, int initialized,
                             sigset_t old_mask, int result) {
    for (int i = 0; i < initialized; ++i) {
        if (sem_destroy(&config->semaphores[i].value) < 0) {
            perror("sem_destroy");
            result = -1;
        }
    }

    if (sigaddset(&old_mask, SIGPIPE) < 0 ||
        sigprocmask(SIG_SETMASK, &old_mask, NULL) < 0) {
        perror("restore signal mask");
        result = -1;
    }
    return result;
}

static int abort_scheduler(Config *config, int initialized,
                           sigset_t old_mask, int completed) {
    if (cancel_jobs(config) < 0) {
        fprintf(stderr, "Cancellation reported an OS error\n");
    }
    fprintf(stderr, "DAG aborted (completed=%d of %d)\n",
            completed, config->job_count);

    return cleanup_scheduler(config, initialized, old_mask, -1);
}

int run_scheduler(Config *config) {
    int initialized = 0;

    sigset_t events;
    sigset_t blocked;
    sigset_t old_mask;
    if (sigemptyset(&events) < 0 ||
        sigaddset(&events, SIGCHLD) < 0 ||
        sigaddset(&events, SIGINT) < 0 ||
        sigaddset(&events, SIGTERM) < 0) {
        perror("signal set");
        return -1;
    }
    blocked = events;
    if (sigaddset(&blocked, SIGPIPE) < 0 ||
        sigprocmask(SIG_BLOCK, &blocked, &old_mask) < 0) {
        perror("sigprocmask");
        return -1;
    }

    for (int i = 0; i < config->semaphore_count; i++) {
        Semaphore *res = &config->semaphores[i];
        if (sem_init(&res->value, 0, res->capacity) < 0) {
            perror("sem_init");
            return cleanup_scheduler(config, initialized, old_mask, -1);
        }
        initialized++;
    }

    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0) {
        perror("clock_gettime");
        return cleanup_scheduler(config, initialized, old_mask, -1);
    }

    int running = 0;
    int completed = 0;
    int peak = 0;

    while (completed < config->job_count) {
        const struct timespec zero = {0, 0};
        int event;
        do {
            event = sigtimedwait(&events, NULL, &zero);
            if (event == SIGINT || event == SIGTERM) {
                fprintf(stderr, "Interrupted by signal %d\n", event);
                return abort_scheduler(config, initialized, old_mask, completed);
            }
        } while (event >= 0 || errno == EINTR);

        if (errno != EAGAIN) {
            perror("sigtimedwait");
            return abort_scheduler(config, initialized, old_mask, completed);
        }

        while (running > 0) {
            int status;
            pid_t pid = waitpid(-1, &status, WNOHANG);
            if (pid < 0) {
                if (errno == EINTR) {
                    continue;
                }
                perror("waitpid");
                return abort_scheduler(config, initialized, old_mask, completed);
            }
            if (pid == 0) {
                break;
            }

            int index = -1;
            for (int i = 0; i < config->job_count; i++) {
                if (config->jobs[i].state == RUNNING &&
                    config->jobs[i].pid == pid) {
                    index = i;
                    break;
                }
            }
            if (index < 0) {
                fprintf(stderr, "Unexpected child PID %ld\n", (long)pid);
                return abort_scheduler(config, initialized, old_mask, completed);
            }

            Job *job = &config->jobs[index];
            --running;
            int success = WIFEXITED(status) && (WEXITSTATUS(status) == 0);
            job->state = success ? DONE : FAILED;

            if (!success) {
                if (WIFEXITED(status)) {
                    fprintf(stderr, "FAILED %s: exit code %d\n",
                            job->id, WEXITSTATUS(status));
                } else if (WIFSIGNALED(status)) {
                    fprintf(stderr, "FAILED %s: signal %d\n",
                            job->id, WTERMSIG(status));
                } else {
                    fprintf(stderr, "FAILED %s: unexpected status\n", job->id);
                }

                if (kill(-pid, SIGKILL) < 0 && errno != ESRCH) {
                    perror("kill failed job group");
                }
                if (release_resource(config, job) < 0) {
                    fprintf(stderr, "Could not release resource of %s\n", job->id);
                }
                return abort_scheduler(config, initialized, old_mask, completed);
            }

            if (release_resource(config, job) < 0) {
                return abort_scheduler(config, initialized, old_mask, completed);
            }
            completed++;

            for (int j = 0; j < config->job_count; j++) {
                if (config->edges[index][j]) {
                    --config->jobs[j].remaining;
                }
            }

            if (log_event(&start, "DONE", job, running) < 0) {
                return abort_scheduler(config, initialized, old_mask, completed);
            }
        }

        for (int i = 0; i < config->job_count && running < config->max_parallel; i++) {
            Job *job = &config->jobs[i];
            if (job->state != PENDING || job->remaining != 0) {
                continue;
            }

            if (job->semaphore_index >= 0) {
                Semaphore *res = &config->semaphores[job->semaphore_index];
                int acquired;
                do {
                    acquired = sem_trywait(&res->value);
                } while (acquired < 0 && errno == EINTR);

                if (acquired < 0) {
                    if (errno == EAGAIN) {
                        continue; // мб друга джоба использует другой семафор и он свободный
                    }
                    perror("sem_trywait");
                    return abort_scheduler(config, initialized, old_mask, completed);
                }
            }

            pid_t pid = fork();
            if (pid < 0) {
                perror("fork");
                if (release_resource(config, job) < 0) {
                    fprintf(stderr, "Could not release resource after fork\n");
                }
                return abort_scheduler(config, initialized, old_mask, completed);
            }

            if (pid == 0) {
                if (setpgid(0, 0) < 0) {
                    perror("setpgid child");
                    _exit(126); // команда найдена, но не м б выполнена 
                }
                if (sigprocmask(SIG_SETMASK, &old_mask, NULL) < 0) {
                    perror("sigprocmask child");
                    _exit(126);
                }
                execl("/bin/sh", "sh", "-c", job->command, (char *)NULL);
                perror("execl");
                _exit(127); // команда не найдена
            }

            job->pid = pid;
            job->state = RUNNING;
            running++;
            if (running > peak) {
                peak = running;
            }

            if (setpgid(pid, pid) < 0 && errno != EACCES && errno != ESRCH) {
                perror("setpgid parent");
                return abort_scheduler(config, initialized, old_mask, completed);
            }
            if (log_event(&start, "START", job, running) < 0) {
                return abort_scheduler(config, initialized, old_mask, completed);
            }
        }

        if (completed == config->job_count) {
            break;
        }
        if (running == 0) {
            fprintf(stderr, "No jobs running and unfinished DAG\n");
            return abort_scheduler(config, initialized, old_mask, completed);
        }

        do {
            event = sigwaitinfo(&events, NULL);
        } while (event < 0 && errno == EINTR);

        if (event < 0) {
            perror("sigwaitinfo");
            return abort_scheduler(config, initialized, old_mask, completed);
        }
        if (event == SIGINT || event == SIGTERM) {
            fprintf(stderr, "Interrupted by signal %d\n", event);
            return abort_scheduler(config, initialized, old_mask, completed);
        }
    }

    struct timespec end;
    if (clock_gettime(CLOCK_MONOTONIC, &end) < 0) {
        perror("clock_gettime");
        return cleanup_scheduler(config, initialized, old_mask, -1);
    }
    double elapsed = (double)(end.tv_sec - start.tv_sec) +
                     (double)(end.tv_nsec - start.tv_nsec) / 1e9;

    if (printf("SUCCESS jobs=%d peak=%d elapsed=%.3f s\n",
               completed, peak, elapsed) < 0 || fflush(stdout) == EOF) {
        perror("stdout");
        return cleanup_scheduler(config, initialized, old_mask, -1);
    }

    return cleanup_scheduler(config, initialized, old_mask, 0);
}
