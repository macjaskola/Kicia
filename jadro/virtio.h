/* Kicia - wspólne dla urządzeń virtio podłączonych przez pamięć (virtio-mmio). */
#pragma once
#include "fs.h"
#define VIRTIO_SLOTS 32
#define VIRTIO_SLOT(i) ((char *)__va(0x0a000000UL + 0x200 * (i)))
#define VIRTIO_IRQ 48
enum { R_MAGIC = 0x00, R_VERSION = 0x04, R_DEVICE = 0x08, R_FEATURES = 0x10, R_FEATURES_SEL = 0x14, R_DRV_FEATURES = 0x20, R_DRV_FEATURES_SEL = 0x24,
	R_PAGE_SIZE = 0x28, R_QUEUE_SEL = 0x30, R_QUEUE_MAX = 0x34, R_QUEUE_NUM = 0x38, R_QUEUE_ALIGN = 0x3c, R_QUEUE_PFN = 0x40, R_QUEUE_READY = 0x44,
	R_NOTIFY = 0x50, R_IRQ_STATUS = 0x60, R_IRQ_ACK = 0x64, R_STATUS = 0x70, R_DESC = 0x80, R_AVAIL = 0x90, R_USED = 0xa0, R_CONFIG = 0x100 };
static inline void virtio_addr(char *b, int reg, void *p) { u64 a = __pa(p); writel(a, b + reg); writel(a >> 32, b + reg + 4); }
/* Wspólny początek rozmowy z urządzeniem: want to potrzebne cechy z pierwszych 32. Zwraca przyznane albo -1. */
static inline s64 virtio_hello(char *b, u32 want)
{
	u32 ver = readl(b + R_VERSION);
	writel(0, b + R_FEATURES_SEL); want &= readl(b + R_FEATURES);
	writel(0, b + R_DRV_FEATURES_SEL); writel(want, b + R_DRV_FEATURES);
	if (ver < 2) { writel(PAGE_SIZE, b + R_PAGE_SIZE); return want; }
	writel(1, b + R_DRV_FEATURES_SEL); writel(1, b + R_DRV_FEATURES);	/* VIRTIO_F_VERSION_1 */
	writel(1 | 2 | 8, b + R_STATUS);
	return readl(b + R_STATUS) & 8 ? (s64)want : -1;
}
/* Podaje urządzeniu kolejkę nr 0. used musi leżeć od nowej strony, zaraz po desc i avail (tak chce stara wersja). */
static inline void virtio_queue(char *b, u32 n, void *desc, void *avail, void *used)
{
	writel(n, b + R_QUEUE_NUM);
	if (readl(b + R_VERSION) >= 2) {
		virtio_addr(b, R_DESC, desc); virtio_addr(b, R_AVAIL, avail); virtio_addr(b, R_USED, used);
		writel(1, b + R_QUEUE_READY);
	} else { writel(PAGE_SIZE, b + R_QUEUE_ALIGN); writel(__pa(desc) >> PAGE_SHIFT, b + R_QUEUE_PFN); }
}
