/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * npt_ring_qos_class: a lone ring runs USER_INTERACTIVE and the rings of
 * a multi-ring context run USER_INITIATED, and a ring thread gets that
 * class when it asks for it.
 */

#include "config.h"

#include <stdio.h>

#if defined(__APPLE__)
#include <pthread.h>

#include "neptune/npt_ring.h"

static int tests_run = 0;
static int tests_failed = 0;

#define RUN_TEST(fn)                                     \
   do {                                                  \
      tests_run++;                                       \
      printf("  %-50s ", #fn);                           \
      fflush(stdout);                                    \
      if (fn()) {                                        \
         printf("PASS\n");                               \
      } else {                                           \
         printf("FAIL\n");                               \
         tests_failed++;                                 \
      }                                                  \
   } while (0)

#define EXPECT(cond)                                     \
   do {                                                  \
      if (!(cond)) {                                     \
         fprintf(stderr, "    EXPECT failed: %s:%d: %s\n", \
                 __FILE__, __LINE__, #cond);             \
         return 0;                                       \
      }                                                  \
   } while (0)

static int
test_single_ring_is_user_interactive(void)
{
   EXPECT(npt_ring_qos_class(false) == QOS_CLASS_USER_INTERACTIVE);
   return 1;
}

static int
test_multi_ring_is_user_initiated(void)
{
   EXPECT(npt_ring_qos_class(true) == QOS_CLASS_USER_INITIATED);
   return 1;
}

struct applied {
   bool multi_ring;
   int rc;
   qos_class_t got;
};

static void *
apply_ring_qos(void *arg)
{
   struct applied *a = arg;
   a->rc = pthread_set_qos_class_self_np(npt_ring_qos_class(a->multi_ring), 0);
   pthread_get_qos_class_np(pthread_self(), &a->got, NULL);
   return NULL;
}

static int
applies_on_a_thread(bool multi_ring)
{
   struct applied a = { .multi_ring = multi_ring, .rc = -1 };
   pthread_t t;
   EXPECT(pthread_create(&t, NULL, apply_ring_qos, &a) == 0);
   EXPECT(pthread_join(t, NULL) == 0);
   EXPECT(a.rc == 0);
   EXPECT(a.got == npt_ring_qos_class(multi_ring));
   return 1;
}

static int
test_single_ring_class_applies(void)
{
   return applies_on_a_thread(false);
}

static int
test_multi_ring_class_applies(void)
{
   return applies_on_a_thread(true);
}

int
main(void)
{
   printf("neptune ring QoS:\n");
   RUN_TEST(test_single_ring_is_user_interactive);
   RUN_TEST(test_multi_ring_is_user_initiated);
   RUN_TEST(test_single_ring_class_applies);
   RUN_TEST(test_multi_ring_class_applies);
   printf("%d/%d passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
#else
int
main(void)
{
   printf("neptune ring QoS: Darwin only, skipped\n");
   return 77;
}
#endif
