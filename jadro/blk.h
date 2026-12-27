/* Kicia - dyski: kolejka żądań i partycje (dysk.c). */
#pragma once
#include "fs.h"
#define SECTOR 512UL
#define BREQ_SEGS 32
struct disk;
/* Jeden dysk albo jedna partycja; numery sektorów liczymy od jej początku. */
struct blkdev { struct disk *d; char name[12]; u32 minor; u64 start, sectors; int mounted; };
enum { BLK_READ, BLK_WRITE, BLK_FLUSH = 4, BLK_DISCARD = 11 };
struct breq {
	struct list_head list;		/* do dyspozycji wołającego */
	struct { u32 type, prio; u64 sector; } h;
	struct { u64 sector; u32 n, flags; } trim;
	int nseg; struct { void *p; u32 len; } seg[BREQ_SEGS];
	u8 status; bool done;
};
void breq_init(struct breq *r, struct blkdev *b, int type, u64 sector);
static inline bool breq_add(struct breq *r, void *p, u32 len)
{
	if (r->nseg == BREQ_SEGS) return false;
	r->seg[r->nseg].p = p; r->seg[r->nseg++].len = len;
	return true;
}
void blk_submit(struct blkdev *b, struct breq *r);	/* r i dane muszą istnieć, aż r->done */
int blk_poll(struct blkdev *b, struct breq *r);		/* czeka, nie oddając procesora */
int blk_wait(struct blkdev *b, struct breq *r);		/* czeka, śpiąc; tylko w zadaniach jądra i na początku wywołań */
int blk_rw(struct blkdev *b, int type, u64 sector, void *p, size_t len);	/* krótka operacja od ręki */
bool blk_can_trim(struct blkdev *b), blk_readonly(struct blkdev *b);
struct blkdev *blk_find(u64 rdev);
void blk_init(void);
struct super *ext_mount(struct blkdev *b, const char *type);
void disk_umount_wait(void);
extern const struct file_ops blkdev_ops;
