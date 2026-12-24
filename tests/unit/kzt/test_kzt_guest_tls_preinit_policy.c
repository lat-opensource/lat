/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <stdio.h>
#include <stdlib.h>

#include "kzt-guest-tls.h"

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__,           \
                    __LINE__, #condition);                                   \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static void test_normal_and_confirmed_refresh_continue(void)
{
    CHECK(kzt_guest_tls_callback_refresh_decision(0, 0, 0, 0) ==
          KZT_GUEST_TLS_CALLBACK_CONTINUE);
    CHECK(kzt_guest_tls_callback_refresh_decision(0, 1, 0, 0) ==
          KZT_GUEST_TLS_CALLBACK_CONTINUE);
    CHECK(kzt_guest_tls_callback_refresh_decision(0, 1, 0, 1) ==
          KZT_GUEST_TLS_CALLBACK_CONTINUE);
}

static void test_unconfirmed_success_is_fatal(void)
{
    CHECK(kzt_guest_tls_callback_refresh_decision(0, 0, 1, 0) ==
          KZT_GUEST_TLS_CALLBACK_FATAL);
    CHECK(kzt_guest_tls_callback_refresh_decision(0, 1, 1, 0) ==
          KZT_GUEST_TLS_CALLBACK_FATAL);
    CHECK(kzt_guest_tls_callback_refresh_decision(0, 1, 1, 1) ==
          KZT_GUEST_TLS_CALLBACK_FATAL);
}

static void test_busy_without_deferred_confirmation_stays_non_fatal(void)
{
    CHECK(kzt_guest_tls_callback_refresh_decision(
              KZT_GUEST_TLS_REFRESH_BUSY, 0, 0, 0) ==
          KZT_GUEST_TLS_CALLBACK_CONTINUE);
    CHECK(kzt_guest_tls_callback_refresh_decision(
              KZT_GUEST_TLS_REFRESH_BUSY, 0, 0, 1) ==
          KZT_GUEST_TLS_CALLBACK_CONTINUE);
}

static void test_busy_with_deferred_confirmation_retries_once_then_fails(void)
{
    CHECK(kzt_guest_tls_callback_refresh_decision(
              KZT_GUEST_TLS_REFRESH_BUSY, 1, 1, 0) ==
          KZT_GUEST_TLS_CALLBACK_RETRY_ONCE);
    CHECK(kzt_guest_tls_callback_refresh_decision(
              KZT_GUEST_TLS_REFRESH_BUSY, 1, 1, 1) ==
          KZT_GUEST_TLS_CALLBACK_FATAL);
    CHECK(kzt_guest_tls_callback_refresh_decision(
              KZT_GUEST_TLS_REFRESH_BUSY, 0, 1, 0) ==
          KZT_GUEST_TLS_CALLBACK_RETRY_ONCE);
    CHECK(kzt_guest_tls_callback_refresh_decision(
              KZT_GUEST_TLS_REFRESH_BUSY, 0, 1, 1) ==
          KZT_GUEST_TLS_CALLBACK_FATAL);
}

static void test_hard_errors_are_always_fatal(void)
{
    for (int pending_before = 0; pending_before <= 1; ++pending_before) {
        for (int pending_after = 0; pending_after <= 1; ++pending_after) {
            for (int retried = 0; retried <= 1; ++retried) {
                CHECK(kzt_guest_tls_callback_refresh_decision(
                          -1, pending_before, pending_after, retried) ==
                      KZT_GUEST_TLS_CALLBACK_FATAL);
            }
        }
    }
}

int main(void)
{
    test_normal_and_confirmed_refresh_continue();
    test_unconfirmed_success_is_fatal();
    test_busy_without_deferred_confirmation_stays_non_fatal();
    test_busy_with_deferred_confirmation_retries_once_then_fails();
    test_hard_errors_are_always_fatal();
    puts("kzt Guest TLS preinit policy tests: PASS");
    return 0;
}
