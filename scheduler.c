#include "scheduler.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int log_event(const struct timespec *start, const char *event,
                     const Job *job, int running)
{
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

static int release_resource(Config *config, const Job *job)
{
    if (job->semaphore_index >= 0) {
        if (sem_post(&config->semaphores[job->semaphore_index].value) < 0) {
            perror("sem_post");
            return -1;
        }
    }
    return 0;
}

static int cancel_jobs(Config *config)
{
    int result = 0;

    /* Send signals to every active group before waiting for any one job. */
    for (int i = 0; i < config->job_count; ++i) {
        Job *job = &config->jobs[i];
        if (job->state == RUNNING) {
            if (kill(-job->pid, SIGKILL) < 0 && errno != ESRCH) {
                perror("kill process group");
                result = -1;
            }
            /* Also cover a fork followed by a failed setpgid. */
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

int run_scheduler(Config *config)
{
    int initialized = 0;
    int result = -1;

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

    for (int i = 0; i < config->semaphore_count; ++i) {
        Resource *res = &config->semaphores[i];
        if (sem_init(&res->value, 0, res->capacity) < 0) {
            perror("sem_init");
            goto cleanup;
        }
        ++initialized;
    }

    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0) {
        perror("clock_gettime");
        goto cleanup;
    }

    int running = 0;
    int completed = 0;
    int peak = 0;

    while (completed < config->job_count) {
        /* Check for pending signals without blocking. */
        const struct timespec zero = {0, 0};
        int event;
        do {
            event = sigtimedwait(&events, NULL, &zero);
            if (event == SIGINT || event == SIGTERM) {
                fprintf(stderr, "Interrupted by signal %d\n", event);
                goto abort_dag;
            }
        } while (event >= 0 || errno == EINTR);

        if (errno != EAGAIN) {
            perror("sigtimedwait");
            goto abort_dag;
        }

        /* Reap ALL available child statuses before starting new jobs. */
        while (running > 0) {
            int status;
            pid_t pid = waitpid(-1, &status, WNOHANG);
            if (pid < 0) {
                if (errno == EINTR) {
                    continue;
                }
                perror("waitpid");
                goto abort_dag;
            }
            if (pid == 0) {
                break;
            }

            int index = -1;
            for (int i = 0; i < config->job_count; ++i) {
                if (config->jobs[i].state == RUNNING &&
                    config->jobs[i].pid == pid) {
                    index = i;
                    break;
                }
            }
            if (index < 0) {
                fprintf(stderr, "Unexpected child PID %ld\n", (long)pid);
                goto abort_dag;
            }

            Job *job = &config->jobs[index];
            --running;
            int success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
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
                /* A failed shell may still have descendants in its group. */
                if (kill(-pid, SIGKILL) < 0 && errno != ESRCH) {
                    perror("kill failed job group");
                }
                if (release_resource(config, job) < 0) {
                    fprintf(stderr, "Could not release resource of %s\n", job->id);
                }
                goto abort_dag;
            }

            if (release_resource(config, job) < 0) {
                goto abort_dag;
            }
            ++completed;

            for (int j = 0; j < config->job_count; ++j) {
                if (config->edges[index][j]) {
                    --config->jobs[j].remaining;
                }
            }

            if (log_event(&start, "DONE", job, running) < 0) {
                goto abort_dag;
            }
        }

        /* Greedy dispatch: scan ready jobs and skip busy semaphores. */
        for (int i = 0; i < config->job_count &&
                        running < config->max_parallel; ++i) {
            Job *job = &config->jobs[i];
            if (job->state != PENDING || job->remaining != 0) {
                continue;
            }

            if (job->semaphore_index >= 0) {
                Resource *res = &config->semaphores[job->semaphore_index];
                int acquired;
                do {
                    acquired = sem_trywait(&res->value);
                } while (acquired < 0 && errno == EINTR);

                if (acquired < 0) {
                    if (errno == EAGAIN) {
                        continue;
                    }
                    perror("sem_trywait");
                    goto abort_dag;
                }
            }

            pid_t pid = fork();
            if (pid < 0) {
                perror("fork");
                if (release_resource(config, job) < 0) {
                    fprintf(stderr, "Could not release resource after fork\n");
                }
                goto abort_dag;
            }

            if (pid == 0) {
                if (setpgid(0, 0) < 0) {
                    perror("setpgid child");
                    _exit(126);
                }
                if (sigprocmask(SIG_SETMASK, &old_mask, NULL) < 0) {
                    perror("sigprocmask child");
                    _exit(126);
                }
                execl("/bin/sh", "sh", "-c", job->command, (char *)NULL);
                perror("execl");
                _exit(127);
            }

            job->pid = pid;
            job->state = RUNNING;
            ++running;
            if (running > peak) {
                peak = running;
            }

            /* Both sides call setpgid to remove the fork/exec race. */
            if (setpgid(pid, pid) < 0 && errno != EACCES && errno != ESRCH) {
                perror("setpgid parent");
                goto abort_dag;
            }
            if (log_event(&start, "START", job, running) < 0) {
                goto abort_dag;
            }
        }

        if (completed == config->job_count) {
            break;
        }
        if (running == 0) {
            fprintf(stderr, "No jobs running and unfinished DAG\n");
            goto abort_dag;
        }

        /* Signals stay blocked, so a child exit cannot be lost here. */
        do {
            event = sigwaitinfo(&events, NULL);
        } while (event < 0 && errno == EINTR);

        if (event < 0) {
            perror("sigwaitinfo");
            goto abort_dag;
        }
        if (event == SIGINT || event == SIGTERM) {
            fprintf(stderr, "Interrupted by signal %d\n", event);
            goto abort_dag;
        }
    }

    struct timespec end;
    if (clock_gettime(CLOCK_MONOTONIC, &end) < 0) {
        perror("clock_gettime");
        goto cleanup;
    }
    double elapsed = (double)(end.tv_sec - start.tv_sec) +
                     (double)(end.tv_nsec - start.tv_nsec) / 1e9;

    if (printf("SUCCESS jobs=%d peak=%d elapsed=%.3f s\n",
               completed, peak, elapsed) < 0 || fflush(stdout) == EOF) {
        perror("stdout");
        goto cleanup;
    }

    result = 0;
    goto cleanup;

abort_dag:
    if (cancel_jobs(config) < 0) {
        fprintf(stderr, "Cancellation reported an OS error\n");
    }
    fprintf(stderr, "DAG aborted (completed=%d of %d)\n",
            completed, config->job_count);

cleanup:
    for (int i = 0; i < initialized; ++i) {
        if (sem_destroy(&config->semaphores[i].value) < 0) {
            perror("sem_destroy");
            result = -1;
        }
    }

    /* The program exits after this function. Keep SIGPIPE blocked when
       a failed output operation may have generated a pending SIGPIPE. */
    if (sigaddset(&old_mask, SIGPIPE) < 0 ||
        sigprocmask(SIG_SETMASK, &old_mask, NULL) < 0) {
        perror("restore signal mask");
        result = -1;
    }
    return result;
}
