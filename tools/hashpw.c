/*
 * hashpw: turn the plain passwords of an account file into salted hashes.
 *
 *   build/hashpw [-r rounds] < accounts.txt > accounts.hashed
 *   build/hashpw -b [-r rounds]        time one password check
 *
 * Each "user password" line becomes "user $6$rounds=N$salt$hash" (SHA-512
 * crypt, 16 random salt characters). Comments, blank lines and lines already
 * hashed are copied unchanged, and the order is kept: account IDs are line
 * numbers. The server checks a hashed password on the worker's event loop,
 * so more rounds slow every login on that worker; see README "Login".
 */
#include <crypt.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_ROUNDS 5000ul

static int salt(unsigned long rounds, char *out, size_t cap)
{
    static const char alphabet[] =
        "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    unsigned char raw[16];
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(raw, 1, sizeof raw, f) != sizeof raw) {
        if (f)
            fclose(f);
        return -1;
    }
    fclose(f);
    char s[sizeof raw + 1];
    for (size_t i = 0; i < sizeof raw; i++)
        s[i] = alphabet[raw[i] % 64];
    s[sizeof raw] = '\0';
    return snprintf(out, cap, "$6$rounds=%lu$%s", rounds, s) < (int)cap ? 0 : -1;
}

static const char *hash(const char *pass, unsigned long rounds, struct crypt_data *data)
{
    char setting[64];
    if (salt(rounds, setting, sizeof setting) < 0)
        return NULL;
    const char *h = crypt_r(pass, setting, data);
    return h && h[0] == '$' ? h : NULL;
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int bench(unsigned long rounds)
{
    static struct crypt_data data;
    const char *h = hash("pass0001", rounds, &data);
    if (!h)
        return 1;
    char stored[256];
    snprintf(stored, sizeof stored, "%s", h);
    enum { N = 50 };
    double t0 = now_ms();
    for (int i = 0; i < N; i++)
        if (!crypt_r("pass0001", stored, &data))
            return 1;
    printf("SHA-512 crypt rounds=%lu: %.2f ms per password check (mean of %d)\n", rounds,
           (now_ms() - t0) / N, N);
    return 0;
}

int main(int argc, char **argv)
{
    unsigned long rounds = DEFAULT_ROUNDS;
    int timing = 0, opt;
    while ((opt = getopt(argc, argv, "r:bh")) != -1) {
        if (opt == 'r') {
            char *end;
            errno = 0;
            rounds = strtoul(optarg, &end, 10);
            if (errno || *end || rounds < 1000 || rounds > 999999999)
                goto usage;
        } else if (opt == 'b') {
            timing = 1;
        } else {
            goto usage;
        }
    }
    if (optind != argc)
        goto usage;
    if (timing)
        return bench(rounds);

    static struct crypt_data data;
    char line[512];
    unsigned n = 0;
    while (fgets(line, sizeof line, stdin)) {
        n++;
        char user[128], pass[256];
        if (line[0] == '#' || sscanf(line, "%127s %255s", user, pass) != 2 || pass[0] == '$') {
            fputs(line, stdout);
            continue;
        }
        const char *h = hash(pass, rounds, &data);
        if (!h) {
            fprintf(stderr, "hashpw: line %u: hashing failed\n", n);
            return 1;
        }
        printf("%s %s\n", user, h);
    }
    memset(&data, 0, sizeof data);
    return ferror(stdin) || fflush(stdout) ? 1 : 0;
usage:
    fprintf(stderr, "usage: %s [-r rounds (1000-999999999)] < accounts > hashed\n"
                    "       %s -b [-r rounds]\n",
            argv[0], argv[0]);
    return 2;
}
