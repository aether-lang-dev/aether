#include <stdio.h>
/* From libaetest.a, which only aetest-req's --libs links. */
extern int aetest_answer(void);

const char* uix_report(void) {
    static char buf[160];
    snprintf(buf, sizeof buf, "cflags=%d req=%d lib=%d opt=%d absent=%d android=%d",
#ifdef UIX_FROM_CFLAGS
             UIX_FROM_CFLAGS,
#else
             0,
#endif
#ifdef AETEST_REQ
             AETEST_REQ,
#else
             0,
#endif
             aetest_answer(),
#if defined(UIX_HAVE_OPT) && defined(AETEST_OPT)
             AETEST_OPT,
#else
             0,
#endif
#if defined(UIX_HAVE_ABSENT)
             1,
#else
             0,
#endif
#if defined(UIX_ONLY_ON_ANDROID)
             1
#else
             0
#endif
    );
    return buf;
}
