#pragma once

/*
 * Per-CPU hash sample insertion.
 *
 * The initial value includes the current event. On a lookup miss, insert
 * without replacing an existing counter. If another writer installed the
 * key, make a single fresh lookup and let the caller accumulate this event.
 * If the map cannot supply a value (e.g. an allocation failure or LRU
 * eviction), drop the sample instead of retrying without a bound.
 *
 * Return a non-NULL existing value only when the caller still needs to
 * accumulate the event. A successful insertion has already counted it.
 *
 * BPF-side per-CPU updates affect the calling CPU slot, rather than every
 * slot. The no-replacement rule preserves an existing slot if the miss
 * becomes stale; it is not a guarantee against LRU or allocation losses.
 */
static __always_inline void *lookup_or_insert_sample(void *map, const void *key,
                                                     const void *initial)
{
    void *value = bpf_map_lookup_elem(map, key);
    if (value)
        return value;

    if (bpf_map_update_elem(map, key, initial, BPF_NOEXIST) == 0)
        return 0;

    return bpf_map_lookup_elem(map, key);
}
