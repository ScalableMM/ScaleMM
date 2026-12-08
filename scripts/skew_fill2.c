#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <unistd.h>

struct memory_info {
    uint64_t total_kib;
    uint64_t free_kib;
};

static uint64_t random_state;

static void print_usage(const char *program)
{
    printf("Usage: %s --occupancy PERCENT [--dry-run]\n", program);
    printf("\n");
    printf("Allocate anonymous 4 KiB pages until estimated global memory\n");
    printf("occupancy reaches PERCENT. Every byte of each page is filled\n");
    printf("with a random lowercase letter from 'a' to 'z'.\n");
    printf("The mapping stays alive until SIGINT or SIGTERM.\n");
    printf("\n");
    printf("Options:\n");
    printf("  --occupancy PERCENT  Target global memory occupancy (1..99)\n");
    printf("  --dry-run            Calculate the allocation without allocating\n");
    printf("  --help               Show this help\n");
    printf("\n");
    printf("Occupancy is estimated as (MemTotal - MemFree) / MemTotal.\n");
}

static int read_memory_info(struct memory_info *info)
{
    FILE *file;
    char line[256];
    int have_total = 0;
    int have_free = 0;

    file = fopen("/proc/meminfo", "r");
    if (!file) {
        perror("fopen /proc/meminfo");
        return -1;
    }

    while (fgets(line, sizeof(line), file)) {
        unsigned long long value;

        if (sscanf(line, "MemTotal: %llu kB", &value) == 1) {
            info->total_kib = (uint64_t)value;
            have_total = 1;
        } else if (sscanf(line, "MemFree: %llu kB", &value) == 1) {
            info->free_kib = (uint64_t)value;
            have_free = 1;
        }

        if (have_total && have_free)
            break;
    }

    fclose(file);

    if (!have_total || !have_free || info->total_kib == 0 ||
        info->free_kib > info->total_kib) {
        fprintf(stderr, "ERROR: invalid MemTotal/MemFree in /proc/meminfo\n");
        return -1;
    }

    return 0;
}

static int parse_percent(const char *text, unsigned int *percent)
{
    char *end;
    long value;

    errno = 0;
    value = strtol(text, &end, 10);
    if (errno || end == text || *end != '\0' || value < 1 || value > 99)
        return -1;

    *percent = (unsigned int)value;
    return 0;
}

static int init_random_state(void)
{
    unsigned char *seed = (unsigned char *)&random_state;
    size_t initialized = 0;

    while (initialized < sizeof(random_state)) {
        ssize_t ret = getrandom(seed + initialized,
                                sizeof(random_state) - initialized, 0);

        if (ret < 0) {
            if (errno == EINTR)
                continue;
            perror("getrandom");
            return -1;
        }

        if (ret == 0) {
            fprintf(stderr, "ERROR: getrandom returned no data\n");
            return -1;
        }

        initialized += (size_t)ret;
    }

    if (random_state == 0)
        random_state = 0x9e3779b97f4a7c15ULL;

    return 0;
}

static uint64_t next_random_u64(void)
{
    uint64_t x = random_state;

    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;

    random_state = x;

    return x * 2685821657736338717ULL;
}

static void fill_random_alphabet(unsigned char *mapping, uint64_t length)
{
    uint64_t offset = 0;

    while (offset < length) {
        uint64_t random = next_random_u64();

        for (unsigned int i = 0; i < 8 && offset < length; i++) {
            unsigned int value = (unsigned int)(random & 0xffU);

            random >>= 8;

            /* Reject values 234..255 to avoid modulo bias (234 = 9 * 26). */
            if (value >= 234U)
                continue;

            mapping[offset++] = (unsigned char)('a' + value % 26U);
        }
    }
}

static void print_memory_plan(const struct memory_info *info,
                              unsigned int target_percent,
                              uint64_t allocation_bytes,
                              uint64_t page_size)
{
    uint64_t total_bytes = info->total_kib * 1024ULL;
    uint64_t free_bytes = info->free_kib * 1024ULL;
    uint64_t used_bytes = total_bytes - free_bytes;
    uint64_t target_used_bytes = total_bytes * target_percent / 100ULL;
    uint64_t pages = allocation_bytes / page_size;

    printf("===== global memory target =====\n");
    printf("MemTotal: %.2f GiB\n", (double)total_bytes / (1024.0 * 1024.0 * 1024.0));
    printf("MemFree: %.2f GiB\n", (double)free_bytes / (1024.0 * 1024.0 * 1024.0));
    printf("Current occupancy: %.3f%%\n",
           100.0 * (double)used_bytes / (double)total_bytes);
    printf("Target occupancy: %u%%\n", target_percent);
    printf("Target used memory: %.2f GiB\n",
           (double)target_used_bytes / (1024.0 * 1024.0 * 1024.0));
    printf("Additional allocation: %.2f GiB (%" PRIu64 " pages)\n",
           (double)allocation_bytes / (1024.0 * 1024.0 * 1024.0), pages);
}

int main(int argc, char **argv)
{
    static const struct option options[] = {
        {"occupancy", required_argument, NULL, 'o'},
        {"dry-run", no_argument, NULL, 'n'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    struct memory_info info = {0};
    unsigned int target_percent = 0;
    int dry_run = 0;
    int option;
    long page_size_long;
    uint64_t page_size;
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t used_bytes;
    uint64_t target_used_bytes;
    uint64_t allocation_bytes;
    uint64_t remainder;
    size_t mapping_length;
    unsigned char *mapping;
    sigset_t signal_set;
    int received_signal;
    int have_occupancy = 0;

    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
        case 'o':
            if (parse_percent(optarg, &target_percent) != 0) {
                fprintf(stderr, "ERROR: --occupancy must be an integer from 1 to 99\n");
                return EXIT_FAILURE;
            }
            have_occupancy = 1;
            break;
        case 'n':
            dry_run = 1;
            break;
        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (optind != argc || !have_occupancy) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    page_size_long = sysconf(_SC_PAGESIZE);
    if (page_size_long <= 0) {
        perror("sysconf(_SC_PAGESIZE)");
        return EXIT_FAILURE;
    }
    page_size = (uint64_t)page_size_long;

    if (read_memory_info(&info) != 0)
        return EXIT_FAILURE;

    total_bytes = info.total_kib * 1024ULL;
    free_bytes = info.free_kib * 1024ULL;
    used_bytes = total_bytes - free_bytes;
    target_used_bytes = total_bytes * target_percent / 100ULL;

    if (used_bytes >= target_used_bytes) {
        allocation_bytes = 0;
    } else {
        allocation_bytes = target_used_bytes - used_bytes;
    }

    remainder = allocation_bytes % page_size;
    if (remainder != 0)
        allocation_bytes += page_size - remainder;

    print_memory_plan(&info, target_percent, allocation_bytes, page_size);

    if (allocation_bytes == 0) {
        printf("Already at or above the requested occupancy; nothing to allocate.\n");
        return EXIT_SUCCESS;
    }

    if (allocation_bytes > SIZE_MAX) {
        fprintf(stderr, "ERROR: requested mapping is larger than this process can map\n");
        return EXIT_FAILURE;
    }
    mapping_length = (size_t)allocation_bytes;

    if (dry_run) {
        printf("DRY-RUN: no memory was allocated.\n");
        return EXIT_SUCCESS;
    }

    if (init_random_state() != 0)
        return EXIT_FAILURE;

    mapping = mmap(NULL, mapping_length, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
        perror("mmap");
        return EXIT_FAILURE;
    }

#ifdef MADV_NOHUGEPAGE
    if (madvise(mapping, mapping_length, MADV_NOHUGEPAGE) != 0) {
        perror("madvise(MADV_NOHUGEPAGE)");
        munmap(mapping, mapping_length);
        return EXIT_FAILURE;
    }
#endif

    printf("Filling %" PRIu64 " pages with random lowercase letters...\n",
           allocation_bytes / page_size);
    fflush(stdout);

    fill_random_alphabet(mapping, allocation_bytes);

#ifdef MADV_COLD
    if (madvise(mapping, mapping_length, MADV_COLD) != 0)
        perror("warning: madvise(MADV_COLD)");
#endif

    if (read_memory_info(&info) == 0) {
        total_bytes = info.total_kib * 1024ULL;
        free_bytes = info.free_kib * 1024ULL;
        used_bytes = total_bytes - free_bytes;
        printf("After allocation: MemFree=%.2f GiB, occupancy=%.3f%%\n",
               (double)free_bytes / (1024.0 * 1024.0 * 1024.0),
               100.0 * (double)used_bytes / (double)total_bytes);
    }

    printf("READY: mapping=%p size=%.2f GiB pages=%" PRIu64 "\n",
           (void *)mapping,
           (double)allocation_bytes / (1024.0 * 1024.0 * 1024.0),
           allocation_bytes / page_size);
    printf("The mapping is retained until SIGINT or SIGTERM.\n");
    fflush(stdout);

    sigemptyset(&signal_set);
    sigaddset(&signal_set, SIGINT);
    sigaddset(&signal_set, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &signal_set, NULL) != 0) {
        perror("sigprocmask");
        munmap(mapping, mapping_length);
        return EXIT_FAILURE;
    }

    if (sigwait(&signal_set, &received_signal) != 0) {
        fprintf(stderr, "ERROR: sigwait failed\n");
        munmap(mapping, mapping_length);
        return EXIT_FAILURE;
    }

    printf("Received signal %d; releasing mapping.\n", received_signal);
    munmap(mapping, mapping_length);
    return EXIT_SUCCESS;
}

