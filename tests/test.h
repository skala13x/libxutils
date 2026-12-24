/* libxutils regression helpers. Tests run without the DirectGate application. */
#ifndef XUTILS_TEST_H
#define XUTILS_TEST_H

#include "xstd.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* On a 32 bit Linux 64 bit offsets turn these calls into open64() and so on. The linker is told to wrap those
   as well (tests/CMakeLists.txt), and what a wrapper calls through has to be the same function */
#if defined(__linux__) && defined(_FILE_OFFSET_BITS) && _FILE_OFFSET_BITS == 64 && __SIZEOF_POINTER__ == 4
#pragma redefine_extname __real_open __real_open64
#pragma redefine_extname __real_fcntl __real_fcntl64
#pragma redefine_extname __real_fstat __real_fstat64
#pragma redefine_extname __real_mkstemp __real_mkstemp64
#pragma redefine_extname __real_readdir __real_readdir64
#endif

#define CHECK(c, msg) \
    do \
    { \
        if (!(c)) \
        { \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, msg); \
            return 1; \
        } \
    } while (0)
/* A child forked by a case leaves through _exit(), which skips the handler that writes its coverage data:
   what the child ran counted for nothing. A coverage build writes the data out first. */
#ifdef XTEST_GCOV_DUMP
void __gcov_dump(void);
#define XTEST_EXIT(status) do { int nXTestExit = (status); __gcov_dump(); _exit(nXTestExit); } while (0)
#else
#define XTEST_EXIT(status) _exit(status)
#endif

#define XTEST_CASE(name) {#name, XTest_##name}
#define XTEST_MAIN(...) \
    int main(int argc, char **argv) \
    { \
        const xtest_case_t cases[] = {__VA_ARGS__}; \
        return XTest_Run(argc, argv, cases, sizeof(cases) / sizeof(*cases)); \
    }

typedef struct xtest_case_ {
    const char *pName;
    int (*pRun)(void);
} xtest_case_t;

static int XTest_Run(int argc, char **argv, const xtest_case_t *pCases, size_t nCount)
{
    xlog_setfl(XLOG_NONE);
    size_t nRun = 0;
    for (size_t i = 0; i < nCount; i++)
    {
        if (argc > 1 && strcmp(argv[1], pCases[i].pName) != 0) continue;
        int nStatus = pCases[i].pRun();
        if (nStatus != 0) return nStatus;
        printf("%s: OK\n", pCases[i].pName);
        nRun++;
    }
    if (nRun == 0) fprintf(stderr, "Unknown regression case\n");
    return nRun > 0 ? 0 : 1;
}

#endif
