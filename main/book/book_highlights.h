/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：阅读器正文划线本地持久化与索引；数据保存在 TF 卡 JSONL（无卡回退内部存储），
 *       内存缓存置于 PSRAM，绘制阶段零文件 I/O。
 * English: Local persistence and indexing for reader body highlights in JSONL on SD
 *          (falling back to internal flash). Cached in PSRAM; zero I/O during rendering.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "book_layout.h"
#include "book_store.h"

#define BOOK_HIGHLIGHT_TEXT_MAX 768
#define BOOK_HIGHLIGHT_MAX 256

typedef struct {
    uint32_t id;
    uint32_t created_s;
    uint16_t chapter;
    uint32_t byte_start;
    uint32_t byte_end;
    char path[BOOK_STORE_PATH_MAX];
    char title[128];
    char author[96];
    char text[BOOK_HIGHLIGHT_TEXT_MAX];
} book_highlight_t;

/// 重新从存储加载划线列表（仅在进入页面、媒体就绪或保存失败恢复时调用）。
void book_highlights_reload(void);
/// 变更版本号，用于首页/阅读页判断缓存是否刷新。
uint32_t book_highlights_revision(void);
/// 当前已加载的划线总数（按最新在前排序）。
size_t book_highlights_count(void);
/// 读取指定下标（0 为最新）的划线副本。
bool book_highlights_get(size_t index, book_highlight_t *out);
/// 取出指定书籍与章节的划线区间，供排版引擎绘制下划线/边线。
size_t book_highlights_for_chapter(const char *path, uint16_t chapter,
                                   book_layout_span_t *out, size_t cap);
/// 取出指定书籍全部划线在全局数组中的下标（按最新在前）。
size_t book_highlights_for_book(const char *path, size_t *indices, size_t cap);
/// 查找与 [start, end) 重叠的已有划线，返回其 id（无则 0）。
uint32_t book_highlights_find_overlapping(const char *path, uint16_t chapter,
                                          uint32_t start, uint32_t end,
                                          book_highlight_t *out);
/// 新增一条划线（同书同章重叠旧条目自动替换，超上限淘汰最旧条目），原子落盘。
bool book_highlights_add(const char *path, const char *title, const char *author,
                         uint16_t chapter, uint32_t byte_start, uint32_t byte_end,
                         const char *text);
/// 按 id 删除一条划线并原子落盘。
bool book_highlights_remove(uint32_t id);
/// 首页划线回顾是否为随机浏览模式（独立 NVS 命名空间）。
bool book_highlights_home_random(void);
bool book_highlights_set_home_random(bool random);
