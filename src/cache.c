#include "cache.h"

#include "log.h"

void init_cache(Cache* cache) {
    pthread_mutex_init(&cache->cache_global_mutex, NULL);

    size_t limit_mb = DEFAULT_CACHE_MEMORY_MB;
    const char* env = getenv("PROXY_CACHE_MB");
    if (env != NULL && atol(env) > 0) limit_mb = (size_t)atol(env);

    cache->memory_limit = limit_mb * 1024 * 1024;
    atomic_init(&cache->memory_used, 0);
    cache->lru_clock = 0;

    for (int i = 0; i < MAX_CACHE_SIZE; i++) {
        CacheItem* item = &cache->cache[i];

        memset(item->url, '\0', MAX_URL_LEN);

        item->head = NULL;
        item->tail = NULL;
        atomic_init(&item->published_head, NULL);

        item->size = 0;
        item->block_count = 0;
        item->total_downloaded = 0;

        item->LRU = 0;
        item->ref_count = 0;
        item->is_error = 0;
        item->is_loading = 0;
        item->is_size_full = 0;

        pthread_mutex_init(&item->elem_mutex, NULL);
        pthread_cond_init(&item->loading_cond, NULL);
    }
    log_info(0, "START", "Кэш: до %d записей, общий лимит памяти %zu MB, блок %d KB",
             MAX_CACHE_SIZE, limit_mb, CACHE_BLOCK_SIZE / 1024);
}

void destroy_cache(Cache* cache) {
    if (cache == NULL) return;

    for (int i = 0; i < MAX_CACHE_SIZE; ++i) {
        CacheItem* item = &cache->cache[i];
        pthread_mutex_lock(&item->elem_mutex);
        cache_item_clear_data(cache, item);
        pthread_mutex_unlock(&item->elem_mutex);
        pthread_mutex_destroy(&item->elem_mutex);
        pthread_cond_destroy(&item->loading_cond);
    }
    pthread_mutex_destroy(&cache->cache_global_mutex);

    log_info(0, "STOP", "Кэш освобождён");
    free(cache);
}

void cache_item_clear_data(Cache* cache, CacheItem* item) {
    size_t freed = 0;
    CacheBlock* block = item->head;

    while (block != NULL) {
        CacheBlock* next = atomic_load_explicit(
            &block->next,
            memory_order_relaxed
        );

        free(block);
        freed += sizeof(CacheBlock);
        block = next;
    }

    item->head = NULL;
    item->tail = NULL;

    atomic_store_explicit(
        &item->published_head,
        NULL,
        memory_order_relaxed
    );

    item->size = 0;
    item->block_count = 0;
    item->total_downloaded = 0;

    if (freed > 0) {
        atomic_fetch_sub(&cache->memory_used, freed);
    }
}

//выбор и вытеснение одной запист
static int evict_one_locked(Cache* cache, int need_data) {
    int victim = -1;                      //индекс выбранного слота
    unsigned long long min_lru = 0;

    for (int i = 0; i < MAX_CACHE_SIZE; ++i) {
        CacheItem* item = &cache->cache[i];
        pthread_mutex_lock(&item->elem_mutex);

        int candidate = item->url[0] != '\0'
                     && !item->is_loading
                     && item->ref_count == 0
                     && (!need_data || item->head != NULL);

        if (candidate && (victim == -1 || item->LRU < min_lru)) {
            victim = i;
            min_lru = item->LRU;
        }
        pthread_mutex_unlock(&item->elem_mutex);
    }

    if (victim == -1) return -1;

    CacheItem* item = &cache->cache[victim];
    pthread_mutex_lock(&item->elem_mutex);

    if (item->size > 0) {
        char size_str[32];
        format_size(item->size, size_str, sizeof(size_str));
        log_info(0, "EVICT", "вытеснена давно не используемая запись: %.120s (%s)", item->url, size_str);
    }
    cache_item_clear_data(cache, item);
    memset(item->url, '\0', MAX_URL_LEN);
    item->is_error = item->is_loading = item->is_size_full = 0;
    pthread_cond_broadcast(&item->loading_cond);
    pthread_mutex_unlock(&item->elem_mutex);

    return victim;
}

CacheBlock* cache_alloc_block(Cache* cache) {
    pthread_mutex_lock(&cache->cache_global_mutex);

    int ok = 1;
    while (atomic_load(&cache->memory_used) + sizeof(CacheBlock) > cache->memory_limit) {
        if (evict_one_locked(cache, 1) == -1) {
            ok = 0;
            break;
        }
    }
    if (ok) atomic_fetch_add(&cache->memory_used, sizeof(CacheBlock));

    pthread_mutex_unlock(&cache->cache_global_mutex);
    if (!ok) return NULL;

    CacheBlock* block = (CacheBlock*)malloc(sizeof(CacheBlock));
    if (block == NULL) {
        atomic_fetch_sub(&cache->memory_used, sizeof(CacheBlock));
        return NULL;
    }
    atomic_init(&block->next, NULL);
	block->used = 0;
	atomic_init(&block->published_used, 0);
    return block;
}

//поиск или создаие слота
CacheItem* atomic_find_or_add_url(Cache* cache, const char* url) {
    pthread_mutex_lock(&cache->cache_global_mutex);

    CacheItem* item = NULL;
    int free_slot = -1;

    for (int i = 0; i < MAX_CACHE_SIZE; ++i) {
        if (cache->cache[i].url[0] == '\0') {
            if (free_slot == -1) free_slot = i;
            continue;
        }
        if (strcmp(cache->cache[i].url, url) == 0) {
            item = &cache->cache[i];
            break;
        }
    }

    if (item == NULL) {
        if (free_slot == -1) free_slot = evict_one_locked(cache, 0);

        if (free_slot == -1) {
            log_warn(0, "EVICT", "все записи кэша заняты загрузками или клиентами, место под %.120s не нашлось", url);
            pthread_mutex_unlock(&cache->cache_global_mutex);
            return NULL;
        }

        item = &cache->cache[free_slot];
        pthread_mutex_lock(&item->elem_mutex);
        strcpy(item->url, url);
        item->is_loading = item->is_error = item->is_size_full = 0;
        pthread_mutex_unlock(&item->elem_mutex);
    }

    pthread_mutex_lock(&item->elem_mutex);
    item->ref_count++;
    item->LRU = ++cache->lru_clock;
    pthread_mutex_unlock(&item->elem_mutex);

    pthread_mutex_unlock(&cache->cache_global_mutex);
    return item;
}

//освобождение счетчика пользователей
void release_item(Cache* cache, CacheItem* item) {
    pthread_mutex_lock(&item->elem_mutex);
    item->ref_count--;

    if (item->ref_count == 0 && !item->is_loading && item->is_error) {
        cache_item_clear_data(cache, item);
        item->is_error = 0;
        item->is_size_full = 0;
    }
    pthread_mutex_unlock(&item->elem_mutex);
}

void cache_broadcast_shutdown(Cache* cache) {
    if (cache == NULL) return;

    for (int i = 0; i < MAX_CACHE_SIZE; ++i) {
        CacheItem* item = &cache->cache[i];
        pthread_mutex_lock(&item->elem_mutex);
        pthread_cond_broadcast(&item->loading_cond);
        pthread_mutex_unlock(&item->elem_mutex);
    }
}