// Minimal test harness: CHECK aborts with a location, RUN prints the test name.
#pragma once
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            exit(1);                                                         \
        }                                                                    \
    } while (0)
#define CHECK_NEAR(a, b, eps)                                                                       \
    do {                                                                                            \
        double a_ = (a), b_ = (b);                                                                  \
        if (!(fabs(a_ - b_) <= (eps))) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s = %.9g, want %.9g\n", __FILE__, __LINE__, #a, a_, b_);   \
            exit(1);                                                                                \
        }                                                                                           \
    } while (0)
#define RUN(test)                  \
    do {                           \
        printf("  %s\n", #test);   \
        fflush(stdout);            \
        test();                    \
    } while (0)
// Waits up to five seconds for something asynchronous.
#define EVENTUALLY(cond)                                           \
    do {                                                           \
        for (int i_ = 0; i_ < 5000 && !(cond); i_++) usleep(1000); \
        CHECK(cond);                                               \
    } while (0)
