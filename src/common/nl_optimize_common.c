/*
 * 优化层全平台公共实现。
 *
 * slice 视图与 IoT 配置在三平台完全同构（仅 Windows 使用独立文件 API
 * 的内存池/环缓冲/文件传输），统一收敛到本文件，避免三份同步维护。
 */
#include "netleaf_optimize.h"

#include <stdlib.h>
#include <string.h>

struct nl_slice {
    const void* data;
    size_t length;
};

nl_slice_t* nl_slice_create(const void* data, size_t len) {
    nl_slice_t* slice = calloc(1, sizeof(nl_slice_t));
    if (!slice) return NULL;

    slice->data = data;
    slice->length = len;

    return slice;
}

void nl_slice_destroy(nl_slice_t* slice) {
    free(slice);
}

const void* nl_slice_data(const nl_slice_t* slice) {
    return slice ? slice->data : NULL;
}

size_t nl_slice_length(const nl_slice_t* slice) {
    return slice ? slice->length : 0;
}

nl_slice_t* nl_slice_sub(const nl_slice_t* slice, size_t offset, size_t len) {
    if (!slice || offset >= slice->length) return NULL;

    if (offset + len > slice->length) {
        len = slice->length - offset;
    }

    nl_slice_t* sub = calloc(1, sizeof(nl_slice_t));
    if (!sub) return NULL;

    sub->data = (const char*)slice->data + offset;
    sub->length = len;

    return sub;
}

/* IoT Optimization Configuration Implementation */
static nl_iot_optimization_level_t current_iot_level = NL_IOT_OPT_STANDARD;
static nl_iot_config_t current_iot_config = {
    1, 1, 1, 1, 1, 1, 1,
    256 * 1024, 4096, 65536, 100,
    0, 0
};

void nl_iot_set_optimization_level(nl_iot_optimization_level_t level) {
    current_iot_level = level;

    switch (level) {
        case NL_IOT_OPT_MINIMUM:
            nl_iot_apply_minimum_config(&current_iot_config);
            break;
        case NL_IOT_OPT_BASIC:
            nl_iot_apply_basic_config(&current_iot_config);
            break;
        case NL_IOT_OPT_BALANCED:
            nl_iot_apply_balanced_config(&current_iot_config);
            break;
        case NL_IOT_OPT_STANDARD:
        default:
            nl_iot_apply_standard_config(&current_iot_config);
            break;
    }
}

nl_iot_optimization_level_t nl_iot_get_optimization_level(void) {
    return current_iot_level;
}

void nl_iot_set_config(const nl_iot_config_t* config) {
    if (config) {
        memcpy(&current_iot_config, config, sizeof(nl_iot_config_t));
    }
}

void nl_iot_get_config(nl_iot_config_t* config) {
    if (config) {
        memcpy(config, &current_iot_config, sizeof(nl_iot_config_t));
    }
}

void nl_iot_apply_minimum_config(nl_iot_config_t* config) {
    if (!config) return;

    /* 极小设备模式：只保留基本 TCP 功能，禁用所有高级功能 */
    config->enable_memory_pool = 0;
    config->enable_ring_buffer = 0;
    config->enable_zero_copy = 0;
    config->enable_http_server = 0;
    config->enable_websocket = 0;
    config->enable_file_operations = 0;
    config->enable_udp_support = 0;

    config->default_mempool_size = 0;
    config->default_ringbuf_size = 0;
    config->max_buffer_size = 1024;
    config->max_connections = 2;

    config->enable_aggressive_gc = 1;
    config->reduce_thread_priority = 1;
}

void nl_iot_apply_basic_config(nl_iot_config_t* config) {
    if (!config) return;

    /* 基础 IoT 设备模式：基本功能，较小内存占用 */
    config->enable_memory_pool = 1;
    config->enable_ring_buffer = 1;
    config->enable_zero_copy = 0;
    config->enable_http_server = 0;
    config->enable_websocket = 0;
    config->enable_file_operations = 1;
    config->enable_udp_support = 1;

    config->default_mempool_size = 16 * 1024;
    config->default_ringbuf_size = 512;
    config->max_buffer_size = 4096;
    config->max_connections = 5;

    config->enable_aggressive_gc = 1;
    config->reduce_thread_priority = 0;
}

void nl_iot_apply_balanced_config(nl_iot_config_t* config) {
    if (!config) return;

    /* 平衡模式：在内存和性能间取得平衡 */
    config->enable_memory_pool = 1;
    config->enable_ring_buffer = 1;
    config->enable_zero_copy = 1;
    config->enable_http_server = 1;
    config->enable_websocket = 0;
    config->enable_file_operations = 1;
    config->enable_udp_support = 1;

    config->default_mempool_size = 64 * 1024;
    config->default_ringbuf_size = 2048;
    config->max_buffer_size = 32768;
    config->max_connections = 20;

    config->enable_aggressive_gc = 0;
    config->reduce_thread_priority = 0;
}

void nl_iot_apply_standard_config(nl_iot_config_t* config) {
    if (!config) return;

    /* 标准模式：完整功能，适合性能较好的设备 */
    config->enable_memory_pool = 1;
    config->enable_ring_buffer = 1;
    config->enable_zero_copy = 1;
    config->enable_http_server = 1;
    config->enable_websocket = 1;
    config->enable_file_operations = 1;
    config->enable_udp_support = 1;

    config->default_mempool_size = 256 * 1024;
    config->default_ringbuf_size = 4096;
    config->max_buffer_size = 65536;
    config->max_connections = 100;

    config->enable_aggressive_gc = 0;
    config->reduce_thread_priority = 0;
}

int nl_iot_is_feature_enabled(int feature_flag) {
    switch (feature_flag) {
        case NL_IOT_FEATURE_MEMPOOL:
            return current_iot_config.enable_memory_pool;
        case NL_IOT_FEATURE_RINGBUF:
            return current_iot_config.enable_ring_buffer;
        case NL_IOT_FEATURE_ZEROCOPY:
            return current_iot_config.enable_zero_copy;
        case NL_IOT_FEATURE_HTTP:
            return current_iot_config.enable_http_server;
        case NL_IOT_FEATURE_WEBSOCKET:
            return current_iot_config.enable_websocket;
        case NL_IOT_FEATURE_FILE:
            return current_iot_config.enable_file_operations;
        case NL_IOT_FEATURE_UDP:
            return current_iot_config.enable_udp_support;
        default:
            return 0;
    }
}
