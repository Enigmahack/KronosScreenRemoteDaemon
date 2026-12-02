#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../source/midi_source_merge.h"

static unsigned char output[300000];
static size_t output_len;

static void emit(void *opaque, uint8_t byte)
{
    (void)opaque;
    assert(output_len < sizeof(output));
    output[output_len++] = byte;
}

static void reset(struct midi_source_merge *merge)
{
    midi_source_merge_init(merge);
    output_len = 0;
}

static void push(struct midi_source_merge *merge, unsigned int source,
                 const uint8_t *bytes, size_t count)
{
    assert(midi_source_merge_push(merge, source, bytes, count, emit, NULL) == 0);
}

int main(void)
{
    struct midi_source_merge *merge = calloc(1, sizeof(*merge));
    const uint8_t a1[] = {0xf0, 0x42, 0x01};
    const uint8_t a2[] = {0x02, 0xf7};
    const uint8_t b[] = {0xf0, 0x7d, 0x01, 0xf7};
    const uint8_t expected[] = {0xf0, 0x42, 0x01, 0x02, 0xf7,
                                0xf0, 0x7d, 0x01, 0xf7};
    const uint8_t note_a[] = {0x90, 0x3c, 0x40};
    const uint8_t note_b[] = {0x91, 0x3d, 0x41};
    const uint8_t running[] = {0x3e, 0x42};
    const uint8_t expected_notes[] = {0x90, 0x3c, 0x40, 0x91, 0x3d, 0x41,
                                      0x90, 0x3e, 0x42};
    const uint8_t rt_end[] = {0xf8, 0x02, 0xf7};
    const uint8_t rt_expected[] = {0xf0, 0x42, 0x01, 0xf8, 0x02, 0xf7,
                                   0xf0, 0x7d, 0x01, 0xf7};
    const uint8_t invalid[] = {0x90};
    const uint8_t split_note[] = {0x90, 0x3c};
    const uint8_t note_end[] = {0x40};
    const uint8_t program[] = {0xc1, 0x32};
    const uint8_t split_expected[] = {0x90, 0x3c, 0x40, 0xc1, 0x32};
    const uint8_t records_bytes[] = {0, 3, 0, 0xf0, 0x42, 0x01,
                                     1, 4, 0, 0xf0, 0x7d, 0x01, 0xf7,
                                     0, 2, 0, 0x02, 0xf7};
    struct midi_source_records records;
    uint8_t *many = malloc(MIDI_SOURCE_BUFFER_SIZE + 1);
    assert(merge && many);

    reset(merge);
    push(merge, 0, a1, sizeof(a1));
    push(merge, 1, b, sizeof(b));
    push(merge, 0, a2, sizeof(a2));
    assert(output_len == sizeof(expected) && !memcmp(output, expected, sizeof(expected)));

    reset(merge);
    memset(&records, 0, sizeof(records));
    for (size_t i = 0; i < sizeof(records_bytes); i++)
        assert(midi_source_records_feed(&records, merge, records_bytes + i, 1,
                                        emit, NULL) == 0);
    assert(!records.header_len && !records.remaining);
    assert(output_len == sizeof(expected) && !memcmp(output, expected, sizeof(expected)));

    reset(merge);
    push(merge, 0, note_a, sizeof(note_a));
    push(merge, 1, note_b, sizeof(note_b));
    push(merge, 0, running, sizeof(running));
    assert(output_len == sizeof(expected_notes) && !memcmp(output, expected_notes, sizeof(expected_notes)));

    reset(merge);
    push(merge, 0, split_note, sizeof(split_note));
    push(merge, 1, program, sizeof(program));
    push(merge, 0, note_end, sizeof(note_end));
    assert(output_len == sizeof(split_expected) && !memcmp(output, split_expected, sizeof(split_expected)));

    reset(merge);
    push(merge, 0, a1, sizeof(a1));
    push(merge, 1, b, sizeof(b));
    push(merge, 0, rt_end, sizeof(rt_end));
    assert(output_len == sizeof(rt_expected) && !memcmp(output, rt_expected, sizeof(rt_expected)));

    reset(merge);
    push(merge, 0, a1, sizeof(a1));
    assert(midi_source_merge_push(merge, 0, invalid, sizeof(invalid), emit, NULL) < 0);
    assert(output_len == sizeof(a1));

    reset(merge);
    push(merge, 0, a1, sizeof(a1));
    memset(many, 0x01, MIDI_SOURCE_BUFFER_SIZE + 1);
    assert(midi_source_merge_push(merge, 1, many, MIDI_SOURCE_BUFFER_SIZE + 1,
                                  emit, NULL) < 0);

    reset(merge);
    push(merge, 0, a1, sizeof(a1));
    for (int i = 0; i < 256; i++)
        push(merge, 0, many, 1024);
    push(merge, 0, a2, sizeof(a2));
    assert(output_len == sizeof(a1) + 256 * 1024 + sizeof(a2));
    assert(output[0] == 0xf0 && output[output_len - 1] == 0xf7);

    reset(merge);
    memset(&records, 0, sizeof(records));
    {
        const uint8_t bad_source[] = {MIDI_SOURCE_COUNT, 1, 0, 0x00};
        const uint8_t zero_length[] = {0, 0, 0};
        assert(midi_source_records_feed(&records, merge, bad_source, sizeof(bad_source),
                                        emit, NULL) < 0);
        memset(&records, 0, sizeof(records));
        assert(midi_source_records_feed(&records, merge, zero_length, sizeof(zero_length),
                                        emit, NULL) < 0);
    }
    free(many);
    free(merge);
    puts("source merge PASS");
    return 0;
}
