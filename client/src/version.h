/* The version of the whole program: console and Windows host. The Linux host has it in
   host/emotionstream/__init__.py, and tests/test_version.py checks that it is the same.
   Also read by the resource compiler, so nothing but macros here. */
#ifndef PM_VERSION_H
#define PM_VERSION_H

#define PM_APP_MAJOR 1
#define PM_APP_MINOR 3
#define PM_APP_PATCH 11

#define PM_TEXT_(x) #x
#define PM_TEXT(x) PM_TEXT_(x)
#define PM_APP_VERSION PM_TEXT(PM_APP_MAJOR) "." PM_TEXT(PM_APP_MINOR) "." PM_TEXT(PM_APP_PATCH)

#endif
