#pragma once

#if defined(BJIT_STATIC)
#define BJIT_API
#elif defined(_WIN32)
#if defined(BJIT_BUILDING)
#define BJIT_API __declspec(dllexport)
#else
#define BJIT_API __declspec(dllimport)
#endif
#else
#define BJIT_API __attribute__((visibility("default")))
#endif
