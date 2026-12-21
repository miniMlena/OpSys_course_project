#ifndef SCHEDULER_H
#define SCHEDULER_H
#include <semaphore.h>
#include <sys/types.h>
#define MAX_JOBS 256
#define MAX_SEMAPHORES 64
#define NAME_SIZE 64
#define COMMAND_SIZE 4096
#define MAX_CONFIG_SIZE (16 * 1024 * 1024)

typedef enum {
    PENDING,
    RUNNING,
    DONE,
    FAILED,
    CANCELLED
} JobState;

typedef struct {
    char name[NAME_SIZE];
    unsigned int capacity;
    sem_t value;
} Semaphore;

typedef struct {
    char id[NAME_SIZE];
    char command[COMMAND_SIZE];
    char semaphore[NAME_SIZE];
    char dependencies[MAX_JOBS][NAME_SIZE];
    int dependency_count;
    int semaphore_index;
    int remaining;
    pid_t pid;
    JobState state;
} Job;

typedef struct {
    int max_parallel;
    int job_count;
    int semaphore_count;
    Job jobs[MAX_JOBS];
    Semaphore semaphores[MAX_SEMAPHORES];
    unsigned char edges[MAX_JOBS][MAX_JOBS];
} Config;

int load_config(const char *path, Config *config);
int validate_graph(Config *config);
int run_scheduler(Config *config);

#endif
