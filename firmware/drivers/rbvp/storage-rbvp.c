/*
 * Rockbox virtual platform (RBVP): storage, a linear disk behind the NAND API.
 * Each command moves sectors between the disk and the device's window, and the
 * DMA engine moves them between the window and memory.
 */
#include "system.h"
#include "kernel.h"
#include "storage.h"
#include "nand.h"

#define DMA_CH  0

static struct mutex storage_mtx;
static struct semaphore dma_done;
static long last_activity;

static void dma_irq(void)
{
    /* Completion is read from STATUS by the waiting thread; mask until then. */
    DMA_REG(DMA_CH, RBVP_DMA_CTRL) = 0;
    semaphore_release(&dma_done);
}

static int dma_copy(uint32_t dst, uint32_t src, uint32_t len)
{
    uint32_t status;

    DMA_REG(DMA_CH, RBVP_DMA_SRC) = src;
    DMA_REG(DMA_CH, RBVP_DMA_DST) = dst;
    DMA_REG(DMA_CH, RBVP_DMA_LEN) = len;
    DMA_REG(DMA_CH, RBVP_DMA_CTRL) = RBVP_DMA_CTRL_START | RBVP_DMA_CTRL_IRQEN;
    semaphore_wait(&dma_done, TIMEOUT_BLOCK);

    status = DMA_REG(DMA_CH, RBVP_DMA_STATUS);
    DMA_REG(DMA_CH, RBVP_DMA_STATUS) = status;
    return (status & RBVP_DMA_STATUS_DONE) ? 0 : -1;
}

/* The device finishes a command before the write that starts it returns. */
static int disk_command(uint32_t cmd, uint32_t lba, uint32_t count)
{
    uint32_t status;

    STORAGE_REG(RBVP_STORAGE_LBA) = lba;
    STORAGE_REG(RBVP_STORAGE_COUNT) = count;
    STORAGE_REG(RBVP_STORAGE_CMD) = cmd;

    status = STORAGE_REG(RBVP_STORAGE_STATUS);
    STORAGE_REG(RBVP_STORAGE_STATUS) = status;
    return (status & RBVP_STORAGE_STATUS_DONE) ? 0 : -1;
}

int nand_read_sectors(IF_MD(int drive,) sector_t start, int count, void *buf)
{
    uint8_t *ptr = buf;
    int rc = 0;

    IF_MD((void)drive);
    mutex_lock(&storage_mtx);
    last_activity = current_tick;
    discard_dcache_range(buf, count * RBVP_STORAGE_SECTOR_SIZE);

    while(count > 0 && rc == 0)
    {
        int n = MIN(count, RBVP_STORAGE_MAX_SECTORS);
        uint32_t len = n * RBVP_STORAGE_SECTOR_SIZE;

        rc = disk_command(RBVP_STORAGE_CMD_READ, start, n);
        if(rc == 0)
            rc = dma_copy(RBVP_PHYS(ptr), RBVP_STORAGE_WIN_BASE, len);

        start += n;
        ptr += len;
        count -= n;
    }

    mutex_unlock(&storage_mtx);
    return rc;
}

int nand_write_sectors(IF_MD(int drive,) sector_t start, int count,
                       const void *buf)
{
    const uint8_t *ptr = buf;
    int rc = 0;

    IF_MD((void)drive);
    mutex_lock(&storage_mtx);
    last_activity = current_tick;
    commit_dcache_range(buf, count * RBVP_STORAGE_SECTOR_SIZE);

    while(count > 0 && rc == 0)
    {
        int n = MIN(count, RBVP_STORAGE_MAX_SECTORS);
        uint32_t len = n * RBVP_STORAGE_SECTOR_SIZE;

        rc = dma_copy(RBVP_STORAGE_WIN_BASE, RBVP_PHYS(ptr), len);
        if(rc == 0)
            rc = disk_command(RBVP_STORAGE_CMD_WRITE, start, n);

        start += n;
        ptr += len;
        count -= n;
    }

    mutex_unlock(&storage_mtx);
    return rc;
}

int nand_init(void)
{
    mutex_init(&storage_mtx);
    semaphore_init(&dma_done, 1, 0);
    system_set_irq_handler(RBVP_IRQ_DMA0 + DMA_CH, dma_irq);
    system_enable_irq(RBVP_IRQ_DMA0 + DMA_CH);
    return 0;
}

void nand_get_info(IF_MD(int drive,) struct storage_info *info)
{
    IF_MD((void)drive);
    info->sector_size = RBVP_STORAGE_SECTOR_SIZE;
    info->num_sectors = STORAGE_REG(RBVP_STORAGE_CAPACITY);
    info->vendor = "RBVP";
    info->product = "Virtual disk";
    info->revision = "1";
}

long nand_last_disk_activity(void)
{
    return last_activity;
}

int nand_event(long id, intptr_t data)
{
    (void)id;
    (void)data;
    return 0;
}

/* A virtual disk has no power state. */
void nand_spin(void)
{
}

void nand_spindown(int seconds)
{
    (void)seconds;
}

void nand_sleepnow(void)
{
}

void nand_enable(bool on)
{
    (void)on;
}
