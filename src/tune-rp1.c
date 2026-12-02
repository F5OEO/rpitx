// SPDX-License-Identifier: GPL-3.0-or-later
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/gpio.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <misc/rp1_pio_if.h>

enum {
    GPIO = 4,
    GPIO_FUNC_SYS_RIO = 5,
    PIO_SYS_HZ = 200000000, // Nominal rate used by Raspberry Pi's RP1 PIO SDK.
    MAX_DURATION_MS = 1000,
    PAD_TEST_HZ = 200,
    PAD_TEST_MS = 250,
    PAD_TEST_PHASE_CYCLES = 16,
    GPIO_PATH_SIZE = 64,
};

static const char pio_path[] = "/dev/pio0";
static volatile sig_atomic_t stop_signal;

struct tone_plan {
    uint32_t divider_256;
    uint32_t periods;
    uint16_t phase_delay;
};

static void request_stop(int sig)
{
    stop_signal = sig;
}

static int has_compatible(const char *path, const char *compatible)
{
    // Device tree properties contain NUL-separated strings, not lines.
    FILE *file = fopen(path, "rb");
    char *entry = NULL;
    size_t size = 0;
    ssize_t length;
    int found = 0;

    if (!file)
        return 0;
    while ((length = getdelim(&entry, &size, '\0', file)) > 0) {
        if (entry[length - 1] == '\0' && strcmp(entry, compatible) == 0) {
            found = 1;
            break;
        }
    }
    free(entry);
    fclose(file);
    return found;
}

static int find_rp1_gpio(char path[GPIO_PATH_SIZE])
{
    const char prefix[] = "/sys/bus/gpio/devices/";
    glob_t chips = {0};
    int matches = 0;

    if (glob("/sys/bus/gpio/devices/gpiochip*/of_node/compatible", 0, NULL, &chips) == 0) {
        for (size_t i = 0; i < chips.gl_pathc; ++i) {
            const char *property = chips.gl_pathv[i];
            if (!has_compatible(property, "raspberrypi,rp1-gpio"))
                continue;

            const char *chip = property + sizeof(prefix) - 1;
            size_t length = strcspn(chip, "/");
            if (length && length < GPIO_PATH_SIZE - sizeof("/dev/")) {
                snprintf(path, GPIO_PATH_SIZE, "/dev/%.*s", (int)length, chip);
                ++matches;
            }
        }
    }
    globfree(&chips);
    if (matches != 1) {
        fputs("Expected one RP1 GPIO chip in sysfs\n", stderr);
        return -1;
    }
    return 0;
}

static int parse_positive(const char *text, uint32_t max, uint32_t *value)
{
    if (!*text || text[strspn(text, "0123456789")])
        return -1;

    errno = 0;
    unsigned long number = strtoul(text, NULL, 10);
    if (errno || !number || number > max)
        return -1;
    *value = (uint32_t)number;
    return 0;
}

static int plan_tone(uint32_t frequency, uint32_t duration_ms, uint32_t phase_cycles,
                     struct tone_plan *plan)
{
    // Each period takes two instructions with the same delay. The divider is 16.8 fixed point.
    const uint64_t scaled_clock = (uint64_t)(PIO_SYS_HZ / 2) * 256;
    const uint64_t state_machine_hz = (uint64_t)frequency * phase_cycles;
    const uint64_t divider = (scaled_clock + state_machine_hz / 2) / state_machine_hz;

    if (divider < 256 || divider > 0xffffff)
        return -1;
    const uint64_t periods = (scaled_clock * duration_ms) / (divider * phase_cycles * 1000);
    if (!periods || periods > UINT32_MAX)
        return -1;
    plan->divider_256 = (uint32_t)divider;
    plan->periods = (uint32_t)periods;
    // A mandatory one-bit side-set leaves bits 11:8 for an instruction delay of 0–15 cycles.
    plan->phase_delay = (uint16_t)((phase_cycles - 1) << 8);
    return 0;
}

static int pio_request(int fd, unsigned long request, void *argument, const char *description)
{
    const int result = ioctl(fd, request, argument);
    if (result < 0)
        perror(description);
    return result;
}

static int wait_for_tone(uint32_t duration_ms)
{
    // The PIO program stops independently. Allow time for its startup and final instructions.
    uint32_t wait_ms = duration_ms + 20;
    struct timespec wait = {.tv_sec = wait_ms / 1000, .tv_nsec = (wait_ms % 1000) * 1000000L};
    return stop_signal || nanosleep(&wait, NULL) < 0;
}

static int read_pad(int line_fd)
{
    struct gpio_v2_line_values values = {.mask = 1};
    if (ioctl(line_fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &values) < 0) {
        perror("Read physical GPIO4 input");
        return -1;
    }
    return !!(values.bits & 1);
}

static int monitor_pad(int line_fd)
{
    // The GPIO driver reads the RP1 RIO input register even with the pad muxed to PIO.
    const struct timespec sample_interval = {.tv_nsec = 1000000};
    const unsigned int required_rises = 4;
    const unsigned int required_falls = 4;
    unsigned int rises = 0, falls = 0;
    int previous = -1;

    for (int sample = 0; sample <= PAD_TEST_MS && !stop_signal; ++sample) {
        const int value = read_pad(line_fd);
        if (value < 0)
            return 1;
        if (previous == 0 && value == 1)
            ++rises;
        if (previous == 1 && value == 0)
            ++falls;
        previous = value;
        if (nanosleep(&sample_interval, NULL) < 0)
            return 1;
    }

    if (stop_signal)
        return 1;
    if (rises < required_rises || falls < required_falls) {
        fprintf(stderr, "GPIO4 pad toggling unverified (%u rising, %u falling transitions)\n", rises, falls);
        return 1;
    }
    printf("GPIO4 pad toggled (%u rising, %u falling transitions observed)\n", rises, falls);
    return 0;
}

static int run_tone(int gpio_fd, int pio_fd, const struct tone_plan *plan, uint32_t duration_ms,
                    bool verify_pad)
{
    struct sigaction action = {.sa_handler = request_stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
        sigaction(SIGHUP, &action, NULL)) {
        perror("Install signal handlers");
        close(pio_fd);
        return 1;
    }

    struct gpio_v2_line_request line = {
        .offsets = {GPIO},
        .consumer = "rpitx tune-rp1",
        .config.flags = GPIO_V2_LINE_FLAG_INPUT,
        .num_lines = 1,
    };
    if (ioctl(gpio_fd, GPIO_V2_GET_LINE_IOCTL, &line) < 0) {
        perror("Reserve RP1 GPIO4 as input");
        close(pio_fd);
        return 1;
    }

    // Closing pio_fd releases the state machine and its program in the RP1 driver.
    struct rp1_pio_sm_claim_args claim = {.mask = 0};
    int sm = pio_request(pio_fd, PIO_IOC_SM_CLAIM, &claim, "Claim PIO state machine");
    if (sm < 0 || sm >= RP1_PIO_SM_COUNT) {
        if (sm >= RP1_PIO_SM_COUNT)
            fputs("RP1 driver returned an invalid state machine\n", stderr);
        close(pio_fd);
        close(line.fd);
        return 1;
    }

    struct rp1_pio_add_program_args program = {
        .num_instrs = 7,
        .origin = RP1_PIO_ORIGIN_ANY,
        .instrs = {
            0x80a0, // 0: pull block      side 0
            0xa027, // 1: mov x, osr      side 0
            0xe081, // 2: set pindirs, 1 side 0
            0xb042 | plan->phase_delay, // 3: nop        side 1 [phase delay]
            0x0043 | plan->phase_delay, // 4: jmp x--, 3 side 0 [phase delay] (x + 1 periods)
            0xe080, // 5: set pindirs, 0 side 0
            0x0006, // 6: jmp 6          side 0 (park with output disabled)
        },
    };
    int result = 1;
    int offset = pio_request(pio_fd, PIO_IOC_ADD_PROGRAM, &program, "Load finite tone PIO program");
    if (offset < 0)
        goto done;
    if (offset + program.num_instrs > RP1_PIO_INSTRUCTION_COUNT) {
        fputs("RP1 driver returned an invalid program offset\n", stderr);
        goto done;
    }

    // RP1 PIO SM register fields. Wrap around the park instruction only.
    enum { WRAP_BOTTOM = 7, WRAP_TOP = 12, SET_BASE = 5, SIDESET_BASE = 10,
           SET_COUNT = 26, SIDESET_COUNT = 29 };
    uint32_t park = (uint32_t)offset + program.num_instrs - 1;
    struct rp1_pio_sm_init_args init = {
        .sm = (uint16_t)sm,
        .initial_pc = (uint16_t)offset,
        .config = {
            .clkdiv = plan->divider_256 << 8,
            .execctrl = (park << WRAP_BOTTOM) | (park << WRAP_TOP),
            .pinctrl = (GPIO << SET_BASE) | (GPIO << SIDESET_BASE) |
                       (1u << SET_COUNT) | (1u << SIDESET_COUNT),
        },
    };
    struct rp1_pio_sm_set_pindirs_args input = {.sm = (uint16_t)sm, .mask = 1u << GPIO};
    struct rp1_pio_sm_put_args counter = {.sm = (uint16_t)sm, .data = plan->periods - 1};
    struct rp1_pio_sm_set_enabled_args enabled = {.mask = (uint16_t)(1u << sm), .enable = 1};
    struct rp1_gpio_set_function_args function = {.gpio = GPIO, .fn = RP1_GPIO_FUNC_PIO};

    if (pio_request(pio_fd, PIO_IOC_SM_INIT, &init, "Initialize state machine") < 0 ||
        pio_request(pio_fd, PIO_IOC_SM_SET_PINDIRS, &input, "Set PIO pin direction to input") < 0 ||
        pio_request(pio_fd, PIO_IOC_SM_PUT, &counter, "Queue tone period count") < 0)
        goto done;

    if (stop_signal)
        goto done;
    if (pio_request(pio_fd, PIO_IOC_GPIO_SET_FUNCTION, &function, "Route PIO to GPIO4") < 0)
        goto restore;
    if (stop_signal)
        goto restore;
    if (pio_request(pio_fd, PIO_IOC_SM_SET_ENABLED, &enabled, "Start finite tone") < 0)
        goto restore;

    result = verify_pad ? monitor_pad(line.fd) : wait_for_tone(duration_ms);

restore:
    // Restore the input reserved by the GPIO driver before relinquishing it.
    function.fn = GPIO_FUNC_SYS_RIO;
    if (pio_request(pio_fd, PIO_IOC_GPIO_SET_FUNCTION, &function, "Restore GPIO4 input function") < 0)
        result = 1;
    enabled.enable = 0;
    if (pio_request(pio_fd, PIO_IOC_SM_SET_ENABLED, &enabled, "Stop PIO state machine") < 0)
        result = 1;
    if (pio_request(pio_fd, PIO_IOC_SM_SET_PINDIRS, &input, "Release PIO output direction") < 0)
        result = 1;
done:
    close(pio_fd);
    close(line.fd);
    return stop_signal && result ? 128 + stop_signal : result;
}

static void usage(FILE *out)
{
    fputs("Usage: tune-rp1 --check | --verify-pad | (--plan | --tone) FREQUENCY_HZ DURATION_MS\n"
          "  --check       Check device access without reserving or driving GPIO4.\n"
          "  --verify-pad  Drive a short 200 Hz burst and read back the GPIO4 pad.\n"
          "  --plan        Print the nominal frequency and period count without opening hardware.\n"
          "  --tone        Output a finite square wave on GPIO4 for a conducted bench test.\n"
          "                Duration must be 1 to 1000 ms. Disconnect the antenna before output.\n", out);
}

int main(int argc, char **argv)
{
    struct tone_plan plan = {0};
    uint32_t frequency, duration_ms = 0;

    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage(stdout);
        return 0;
    }

    const bool check = argc == 2 && strcmp(argv[1], "--check") == 0;
    const bool verify_pad = argc == 2 && strcmp(argv[1], "--verify-pad") == 0;
    if (verify_pad) {
        duration_ms = PAD_TEST_MS;
        if (plan_tone(PAD_TEST_HZ, duration_ms, PAD_TEST_PHASE_CYCLES, &plan)) {
            fputs("Cannot plan a GPIO4 pad test\n", stderr);
            return 1;
        }
    } else if (!check) {
        if (argc != 4 || (strcmp(argv[1], "--plan") != 0 && strcmp(argv[1], "--tone") != 0)) {
            usage(stderr);
            return 2;
        }
        if (parse_positive(argv[2], PIO_SYS_HZ / 2, &frequency) ||
            parse_positive(argv[3], MAX_DURATION_MS, &duration_ms) ||
            plan_tone(frequency, duration_ms, 1, &plan)) {
            fputs("Frequency or duration is outside the supported range\n", stderr);
            return 2;
        }
        if (strcmp(argv[1], "--plan") == 0) {
            printf("Nominal %.3f Hz, %u periods, divider %u/256\n",
                   (PIO_SYS_HZ / 2.0) * 256 / plan.divider_256, plan.periods, plan.divider_256);
            return 0;
        }
    }

    if (!has_compatible("/sys/firmware/devicetree/base/compatible", "brcm,bcm2712")) {
        fputs("This program requires a Raspberry Pi BCM2712 board with RP1\n", stderr);
        return 1;
    }

    char gpio_path[GPIO_PATH_SIZE];
    if (find_rp1_gpio(gpio_path))
        return 1;
    printf("RP1 GPIO4: %s; RP1 PIO: %s\n", gpio_path, pio_path);

    int gpio_fd = open(gpio_path, O_RDONLY | O_CLOEXEC);
    if (gpio_fd < 0)
        perror(gpio_path);
    int pio_fd = open(pio_path, O_RDWR | O_CLOEXEC);
    if (pio_fd < 0) {
        perror(pio_path);
        if (gpio_fd >= 0)
            close(gpio_fd);
        return 1;
    }
    // Opening the GPIO chip alone leaves its lines untouched.
    if (gpio_fd < 0) {
        close(pio_fd);
        return 1;
    }
    if (check) {
        struct gpio_v2_line_info line = {.offset = GPIO};
        int status = ioctl(gpio_fd, GPIO_V2_GET_LINEINFO_IOCTL, &line);
        if (status < 0)
            perror("Read RP1 GPIO4 line information");
        close(pio_fd);
        close(gpio_fd);
        if (status < 0)
            return 1;
        if (line.flags & GPIO_V2_LINE_FLAG_USED) {
            fprintf(stderr, "RP1 GPIO4 is in use (%s)\n", line.consumer[0] ? line.consumer : "unknown");
            return 1;
        }
        puts("Device access OK. The GPIO4 line is unclaimed.");
        return 0;
    }

    const int result = run_tone(gpio_fd, pio_fd, &plan, duration_ms, verify_pad);
    close(gpio_fd);
    return result;
}
