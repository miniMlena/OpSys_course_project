#include "scheduler.h"

#include <stdio.h>
#include <string.h>

int validate_graph(Config *config)
{
    int n = config->job_count;

    for (int i = 0; i < n; ++i) {
        Job *job = &config->jobs[i];
        for (int j = 0; j < i; ++j) {
            if (strcmp(job->id, config->jobs[j].id) == 0) {
                fprintf(stderr, "Duplicate job: %s\n", job->id);
                return -1;
            }
        }

        if (job->semaphore[0] != '\0') {
            for (int j = 0; j < config->semaphore_count; ++j) {
                if (strcmp(job->semaphore, config->semaphores[j].name) == 0) {
                    job->semaphore_index = j;
                    break;
                }
            }
            if (job->semaphore_index < 0) {
                fprintf(stderr, "Unknown semaphore '%s' in %s\n",
                        job->semaphore, job->id);
                return -1;
            }
        }

        for (int d = 0; d < job->dependency_count; ++d) {
            int predecessor = -1;
            for (int j = 0; j < n; ++j) {
                if (strcmp(job->dependencies[d], config->jobs[j].id) == 0) {
                    predecessor = j;
                    break;
                }
            }
            if (predecessor < 0) {
                fprintf(stderr, "Unknown dependency '%s' in %s\n",
                        job->dependencies[d], job->id);
                return -1;
            }
            if (config->edges[predecessor][i]) {
                fprintf(stderr, "Duplicate dependency in %s\n", job->id);
                return -1;
            }
            config->edges[predecessor][i] = 1;
            ++job->remaining;
        }
    }

    int indegree[MAX_JOBS];
    int queue[MAX_JOBS];
    int head = 0;
    int tail = 0;
    int sources = 0;
    int sinks = 0;

    for (int i = 0; i < n; ++i) {
        indegree[i] = config->jobs[i].remaining;
        if (indegree[i] == 0) {
            queue[tail++] = i;
            ++sources;
        }

        int outgoing = 0;
        for (int j = 0; j < n; ++j) {
            if (config->edges[i][j]) {
                ++outgoing;
            }
        }
        if (outgoing == 0) {
            ++sinks;
        }
    }

    /* Kahn's topological sorting algorithm. */
    while (head < tail) {
        int v = queue[head++];
        for (int j = 0; j < n; ++j) {
            if (config->edges[v][j]) {
                --indegree[j];
                if (indegree[j] == 0) {
                    queue[tail++] = j;
                }
            }
        }
    }

    if (tail != n) {
        fprintf(stderr, "Graph contains a directed cycle\n");
        return -1;
    }
    if (sources == 0 || sinks == 0) {
        fprintf(stderr, "Graph needs at least one source and one sink\n");
        return -1;
    }

    /* One weakly connected component: ignore edge directions. */
    unsigned char visited[MAX_JOBS] = {0};
    head = 0;
    tail = 1;
    queue[0] = 0;
    visited[0] = 1;

    while (head < tail) {
        int v = queue[head++];
        for (int j = 0; j < n; ++j) {
            if (!visited[j] &&
                (config->edges[v][j] || config->edges[j][v])) {
                visited[j] = 1;
                queue[tail++] = j;
            }
        }
    }

    if (tail != n) {
        fprintf(stderr, "Graph has more than one weak component\n");
        return -1;
    }

    if (printf("Graph OK: jobs=%d sources=%d sinks=%d semaphores=%d\n",
               n, sources, sinks, config->semaphore_count) < 0 ||
        fflush(stdout) == EOF) {
        perror("stdout");
        return -1;
    }
    return 0;
}
