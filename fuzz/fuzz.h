/* The fuzz targets, shared by the libFuzzer programs (`make fuzz`) and the corpus replay in tests/test_fuzz.c. */
#ifndef BAREC_FUZZ_H
#define BAREC_FUZZ_H

#include "../src/barec.h"

#include <stddef.h>
#include <stdint.h>

int fuzz_sse(const uint8_t *data, size_t n);
int fuzz_markdown(const uint8_t *data, size_t n);
int fuzz_json(const uint8_t *data, size_t n);
int fuzz_osc11(const uint8_t *data, size_t n);
int fuzz_display_config(const uint8_t *data, size_t n);
int fuzz_chat_stream(const uint8_t *data, size_t n);
int fuzz_strip_controls(const uint8_t *data, size_t n);
int fuzz_bash_timeout(const uint8_t *data, size_t n);

#endif
