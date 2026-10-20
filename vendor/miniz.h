/*
 * miniz.h - header view of the vendored miniz v1.14 release.
 *
 * Upstream source: https://github.com/richgel999/miniz/tree/v114
 * Upstream commit: 48605fb1bd5662effe13b789d866981225e71256
 *
 * The v1.14 release is an intentional single-file library: miniz.c contains
 * both its public declarations and its implementation.  Including this small
 * wrapper exposes only the declarations; vendor/miniz.c is compiled once as
 * the implementation translation unit.
 */
#ifndef ZHAPP_VENDOR_MINIZ_H_INCLUDED
#define ZHAPP_VENDOR_MINIZ_H_INCLUDED

#define MINIZ_HEADER_FILE_ONLY
#include "miniz.c"
#undef MINIZ_HEADER_FILE_ONLY

#endif /* ZHAPP_VENDOR_MINIZ_H_INCLUDED */
