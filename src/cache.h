#ifndef CACHE_H
#define CACHE_H

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CACHE_SIZE 300             //макс количество слотов
#define MAX_URL_LEN 1024
#define CACHE_BLOCK_SIZE (64 * 1024)   //макс размер данных в одном слоте
#define DEFAULT_CACHE_MEMORY_MB 512

typedef struct CacheBlock {
    _Atomic(struct CacheBlock*) next;
    size_t used;                       //колво заполненных байт
	atomic_size_t published_used;
    char data[CACHE_BLOCK_SIZE];       //буфер данных
} CacheBlock;

typedef struct {
    char url[MAX_URL_LEN];

    CacheBlock* head;
    CacheBlock* tail;
	_Atomic(CacheBlock*) published_head;
    size_t size;                //текущий объем данных
    size_t block_count;

    unsigned long long LRU;
    int ref_count;               //счетчик количества потоков держащих карточку
    int is_loading;              //флаг активной фоновой загрузки
    int is_size_full;            //ответ не поместился в лимит
    int is_error;                //флаг неуспешной загрузки
    size_t total_downloaded;
    pthread_mutex_t elem_mutex;
    pthread_cond_t loading_cond;
} CacheItem;

typedef struct {
    CacheItem cache[MAX_CACHE_SIZE];
    pthread_mutex_t cache_global_mutex;

    size_t memory_limit;
    atomic_size_t memory_used;
    unsigned long long lru_clock;
} Cache;

void init_cache(Cache* cache);
void destroy_cache(Cache* cache);

CacheItem* atomic_find_or_add_url(Cache* cache, const char* url);
void release_item(Cache* cache, CacheItem* item);

CacheBlock* cache_alloc_block(Cache* cache);

void cache_item_clear_data(Cache* cache, CacheItem* item);
void cache_broadcast_shutdown(Cache* cache);

#endif
