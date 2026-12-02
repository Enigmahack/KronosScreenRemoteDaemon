#ifndef MIDI_SOURCE_MERGE_H
#define MIDI_SOURCE_MERGE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MIDI_SOURCE_COUNT 6
#define MIDI_SOURCE_BUFFER_SIZE (128u * 1024u)
#define MIDI_SOURCE_BUFFER_MASK (MIDI_SOURCE_BUFFER_SIZE - 1)

struct midi_source_queue {
    uint8_t bytes[MIDI_SOURCE_BUFFER_SIZE];
    uint32_t read_pos;
    uint32_t write_pos;
    uint8_t running_status;
};

struct midi_source_merge {
    struct midi_source_queue source[MIDI_SOURCE_COUNT];
    int owner;
    unsigned int next;
    unsigned int remaining;
    int sysex;
};

struct midi_source_records {
    uint8_t header[3];
    unsigned int header_len;
    unsigned int source;
    unsigned int remaining;
};

typedef void (*midi_source_emit_fn)(void *, uint8_t);

static void midi_source_merge_init(struct midi_source_merge *merge)
{
    unsigned int i;
    for (i = 0; i < MIDI_SOURCE_COUNT; i++) {
        merge->source[i].read_pos = 0;
        merge->source[i].write_pos = 0;
        merge->source[i].running_status = 0;
    }
    merge->owner = -1;
    merge->next = 0;
    merge->remaining = 0;
    merge->sysex = 0;
}

static unsigned int midi_source_message_data(uint8_t status)
{
    if (status < 0xf0)
        return ((status & 0xe0) == 0xc0) ? 1 : 2;
    switch (status) {
    case 0xf1: case 0xf3: return 1;
    case 0xf2: return 2;
    default: return 0;
    }
}

static int midi_source_merge_drain(struct midi_source_merge *merge,
                                   midi_source_emit_fn emit, void *opaque)
{
    for (;;) {
        struct midi_source_queue *source;
        uint8_t byte;
        unsigned int i;

        if (merge->owner < 0) {
            for (i = 0; i < MIDI_SOURCE_COUNT; i++) {
                unsigned int index = (merge->next + i) % MIDI_SOURCE_COUNT;
                if (merge->source[index].read_pos != merge->source[index].write_pos) {
                    merge->owner = (int)index;
                    break;
                }
            }
            if (merge->owner < 0)
                return 0;
        }

        source = &merge->source[merge->owner];
        if (source->read_pos == source->write_pos)
            return 0;
        byte = source->bytes[source->read_pos++ & MIDI_SOURCE_BUFFER_MASK];

        if (byte >= 0xf8) {
            emit(opaque, byte);
            if (merge->sysex || merge->remaining)
                continue;
        } else if (merge->sysex) {
            if (byte == 0xf7) {
                emit(opaque, byte);
                merge->sysex = 0;
            } else if (byte & 0x80) {
                return -1;
            } else {
                emit(opaque, byte);
                continue;
            }
        } else if (byte & 0x80) {
            merge->remaining = 0;
            if (byte < 0xf0) {
                source->running_status = byte;
                merge->remaining = midi_source_message_data(byte);
                emit(opaque, byte);
            } else {
                source->running_status = 0;
                if (byte == 0xf0) {
                    merge->sysex = 1;
                    emit(opaque, byte);
                    continue;
                }
                if (byte != 0xf7) {
                    merge->remaining = midi_source_message_data(byte);
                    emit(opaque, byte);
                }
            }
        } else {
            if (!merge->remaining) {
                if (!source->running_status)
                    goto release;
                merge->remaining = midi_source_message_data(source->running_status);
                emit(opaque, source->running_status);
            }
            emit(opaque, byte);
            merge->remaining--;
        }

        if (merge->remaining)
            continue;
release:
        merge->next = ((unsigned int)merge->owner + 1) % MIDI_SOURCE_COUNT;
        merge->owner = -1;
    }
}

static int midi_source_merge_push(struct midi_source_merge *merge, unsigned int index,
                                  const uint8_t *bytes, size_t count,
                                  midi_source_emit_fn emit, void *opaque)
{
    struct midi_source_queue *source;
    size_t first;

    if (index >= MIDI_SOURCE_COUNT)
        return -1;
    source = &merge->source[index];
    if (count > MIDI_SOURCE_BUFFER_SIZE - (source->write_pos - source->read_pos))
        return -1;
    first = MIDI_SOURCE_BUFFER_SIZE - (source->write_pos & MIDI_SOURCE_BUFFER_MASK);
    if (first > count)
        first = count;
    memcpy(source->bytes + (source->write_pos & MIDI_SOURCE_BUFFER_MASK), bytes, first);
    memcpy(source->bytes, bytes + first, count - first);
    source->write_pos += (uint32_t)count;
    return midi_source_merge_drain(merge, emit, opaque);
}

static int midi_source_records_feed(struct midi_source_records *records,
                                    struct midi_source_merge *merge,
                                    const uint8_t *bytes, size_t count,
                                    midi_source_emit_fn emit, void *opaque)
{
    while (count) {
        size_t take;
        if (!records->remaining) {
            while (count && records->header_len < sizeof(records->header)) {
                records->header[records->header_len++] = *bytes++;
                count--;
            }
            if (records->header_len < sizeof(records->header))
                break;
            records->source = records->header[0];
            records->remaining = records->header[1] | (records->header[2] << 8);
            records->header_len = 0;
            if (records->source >= MIDI_SOURCE_COUNT || !records->remaining)
                return -1;
        }
        take = count < records->remaining ? count : records->remaining;
        if (take && midi_source_merge_push(merge, records->source, bytes, take,
                                           emit, opaque) < 0)
            return -1;
        bytes += take;
        count -= take;
        records->remaining -= (unsigned int)take;
    }
    return 0;
}

#endif
