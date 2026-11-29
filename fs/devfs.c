#include <stddef.h>
#include <stdint.h>
#include <tunix/block.h>
#include <tunix/devfs.h>
#include <tunix/devnum.h>
#include <tunix/klog.h>
#include <tunix/kstring.h>
#include <tunix/partition.h>
#include <tunix/input.h>
#include <tunix/framebuffer.h>
#include <tunix/drm.h>
#include <tunix/virtgpu.h>
#include <tunix/pty.h>
#include <tunix/random.h>
#include <tunix/sound.h>
#include <tunix/time.h>
#include <tunix/tty.h>
#include <tunix/usercopy.h>
#include <tunix/vfs.h>
#include <tunix/vt.h>
#include <uapi/input_event.h>
#include <tunix/errno.h>

#define RTC_RD_TIME 0x80247009UL

struct linux_rtc_time {
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;
    int tm_year;
    int tm_wday;
    int tm_yday;
    int tm_isdst;
};

static int always_ready(struct vfs_node *node) {
    (void)node;
    return 1;
}

static int64_t null_read(struct vfs_node *node, uint64_t offset, size_t size, void *buffer) {
    (void)node;
    (void)offset;
    (void)size;
    (void)buffer;
    return 0;
}

static int64_t discard_write(struct vfs_node *node, uint64_t offset, size_t size,
                             const void *buffer) {
    (void)node;
    (void)offset;
    (void)buffer;
    return (int64_t)size;
}

static int64_t zero_read(struct vfs_node *node, uint64_t offset, size_t size, void *buffer) {
    (void)node;
    (void)offset;
    if (!buffer) return -1;
    memset(buffer, 0, size);
    return (int64_t)size;
}

static int64_t full_write(struct vfs_node *node, uint64_t offset, size_t size, const void *buffer) {
    (void)node;
    (void)offset;
    (void)size;
    (void)buffer;
    return -ENOSPC;
}

static int64_t random_read(struct vfs_node *node, uint64_t offset, size_t size, void *buffer) {
    (void)node;
    (void)offset;
    if (!buffer) return -1;
    random_get_bytes(buffer, size);
    return (int64_t)size;
}

static int64_t random_write(struct vfs_node *node, uint64_t offset, size_t size,
                            const void *buffer) {
    (void)node;
    (void)offset;
    if (!buffer) return -1;
    random_mix(buffer, size);
    return (int64_t)size;
}

static int random_ready(struct vfs_node *node) {
    (void)node;
    return random_is_seeded();
}

static int64_t kmsg_read(struct vfs_node *node, uint64_t offset, size_t size, void *buffer) {
    (void)node;
    return klog_read(offset, size, buffer);
}

static int64_t kmsg_write(struct vfs_node *node, uint64_t offset, size_t size, const void *buffer) {
    (void)node;
    (void)offset;
    return klog_write(size, buffer);
}

static int kmsg_ready(struct vfs_node *node) {
    (void)node;
    return klog_size() != 0;
}

static int64_t rtc_read(struct vfs_node *node, uint64_t offset, size_t size, void *buffer) {
    (void)node;
    uint64_t epoch = time_epoch_seconds();
    if (!buffer || offset >= sizeof(epoch)) return 0;
    size_t available = sizeof(epoch) - (size_t)offset;
    if (size > available) size = available;
    memcpy(buffer, (const uint8_t *)&epoch + offset, size);
    return (int64_t)size;
}

static int64_t rtc_ioctl(struct vfs_node *node, unsigned long request, uint64_t user_argument) {
    (void)node;
    if (request != RTC_RD_TIME) return -EINVAL;
    if (!user_argument) return -EFAULT;
    struct tunix_rtc_time now;
    if (time_get_rtc(&now) != 0) return -EIO;
    struct linux_rtc_time value = {.tm_sec = now.second,
                                   .tm_min = now.minute,
                                   .tm_hour = now.hour,
                                   .tm_mday = now.day,
                                   .tm_mon = now.month - 1,
                                   .tm_year = now.year - 1900,
                                   .tm_wday = now.weekday,
                                   .tm_yday = now.yearday,
                                   .tm_isdst = 0};
    return copy_to_user(user_argument, &value, sizeof(value)) == 0 ? 0 : -EFAULT;
}

static const struct block_device *disk_of(const struct vfs_node *node) {
    return block_device_at(block_device_index_by_name(node->name));
}

static int64_t disk_read(struct vfs_node *node, uint64_t offset, size_t size, void *buffer) {
    return block_device_read_bytes(disk_of(node), offset, size, buffer) == 0 ? (int64_t)size : -1;
}

static int64_t disk_write(struct vfs_node *node, uint64_t offset, size_t size, const void *buffer) {
    return block_device_write_bytes(disk_of(node), offset, size, buffer) == 0 ? (int64_t)size : -1;
}

#define BLKROGET     0x125EUL
#define BLKRRPART    0x125FUL
#define BLKGETSIZE   0x1260UL
#define BLKFLSBUF    0x1261UL
#define BLKSSZGET    0x1268UL
#define BLKDISCARD   0x1277UL
#define BLKIOMIN     0x1278UL
#define BLKIOOPT     0x1279UL
#define BLKPBSZGET   0x127BUL
#define BLKGETSIZE64 0x80081272UL

static int64_t put_value(uint64_t user_argument, const void *value, size_t size) {
    if (!user_argument) return -EFAULT;
    return copy_to_user(user_argument, value, size) == 0 ? 0 : -EFAULT;
}

// BLKRRPART: a whole disk's partitions read again, after a partitioner wrote
// its table. As on Linux, not while one of them is mounted.
static int64_t reread_partitions(const struct block_device *device, const char *name) {
    if (device->parent != -1) return -EINVAL;
    int disk = block_device_index_by_name(name);
    if (disk < 0) return -ENODEV;
    for (const struct vfs_mount *mount = vfs_mounts(); mount; mount = mount->next) {
        if (!mount->dev_major) continue;
        for (int index = 0; index < block_device_count(); index++) {
            const struct block_device *entry = block_device_at(index);
            if (entry && (index == disk || (entry->parent == disk && entry->sectors)) &&
                entry->major == mount->dev_major && entry->minor == mount->dev_minor)
                return -EBUSY;
        }
    }
    block_drop_partitions(disk);
    int before = block_device_count();
    partition_scan_disk(disk);
    // The new table's partitions get their nodes, as a disc's or a stick's do; a
    // partition the new table no longer has keeps a node of no size.
    for (int index = before; index < block_device_count(); index++) devfs_add_block(index);
    return 0;
}

static int64_t disk_ioctl(struct vfs_node *node, unsigned long request, uint64_t user_argument) {
    const struct block_device *device = disk_of(node);
    if (!device) return -ENODEV;
    switch (request) {
    case BLKRRPART: return reread_partitions(device, node->name);
    case BLKGETSIZE64: {
        uint64_t bytes = device->sectors * BLOCK_SECTOR_SIZE;
        return put_value(user_argument, &bytes, sizeof(bytes));
    }
    case BLKGETSIZE: {
        uint64_t sectors = device->sectors;
        return put_value(user_argument, &sectors, sizeof(sectors));
    }
    case BLKSSZGET:
    case BLKPBSZGET:
    case BLKIOMIN:   {
        int size = (int)BLOCK_SECTOR_SIZE;
        if (request != BLKSSZGET) size = 4096;
        return put_value(user_argument, &size, sizeof(size));
    }
    case BLKIOOPT: {
        unsigned value = 0;
        return put_value(user_argument, &value, sizeof(value));
    }
    case BLKROGET: {
        int read_only = device->write == NULL;
        return put_value(user_argument, &read_only, sizeof(read_only));
    }
    case BLKFLSBUF:  return block_device_flush(device) == 0 ? 0 : -EIO;
    case BLKDISCARD: {
        uint64_t range[2];
        if (!user_argument || copy_from_user(range, user_argument, sizeof(range)) != 0)
            return -EFAULT;
        if ((range[0] | range[1]) % BLOCK_SECTOR_SIZE) return -EINVAL;
        if (!device->discard) return -EOPNOTSUPP;
        uint64_t lba = range[0] / BLOCK_SECTOR_SIZE;
        uint64_t count = range[1] / BLOCK_SECTOR_SIZE;
        if (lba > device->sectors || count > device->sectors - lba) return -EINVAL;
        while (count) {
            uint32_t step = count > 0x10000ULL ? 0x10000U : (uint32_t)count;
            if (block_device_discard(device, lba, step) != 0) return -EIO;
            lba += step;
            count -= step;
        }
        return 0;
    }
    default: return -ENOTTY;
    }
}

static int64_t keyboard_read(struct vfs_node *node, uint64_t offset, size_t size, void *buffer) {
    (void)node;
    (void)offset;
    return input_read_scancodes(size, buffer);
}

static int keyboard_ready(struct vfs_node *node) {
    (void)node;
    return input_scancodes_ready();
}

static void keyboard_open(struct vfs_node *node) {
    (void)node;
    input_scancode_open();
}

static void keyboard_close(struct vfs_node *node) {
    (void)node;
    input_scancode_close();
}

static int64_t input_event_ioctl(struct vfs_node *node, unsigned long request,
                                 uint64_t user_argument) {
    if (!node || request != TUNIX_EVIOCGINFO) return -EINVAL;
    if (!user_argument) return -EFAULT;
    struct tunix_input_device_info info;
    unsigned device_id = (unsigned)(uintptr_t)node->data;
    int status = input_get_device_info(device_id, &info);
    if (status != 0) return status;
    return copy_to_user(user_argument, &info, sizeof(info)) == 0 ? 0 : -EFAULT;
}

static struct vfs_node *attach_terminal(struct vfs_node *dev, const char *name, unsigned index,
                                        uint32_t major, uint32_t minor) {
    struct vfs_node *node = vfs_alloc_node(name, VFS_CHARDEVICE);
    if (!node) return NULL;
    node->mode = 0666;
    node->data = (void *)(uintptr_t)index;
    node->read = vt_node_read;
    node->write = vt_node_write;
    node->read_ready = vt_node_ready;
    node->ioctl = vt_node_ioctl;
    node->dev_major = major;
    node->dev_minor = minor;
    node->gid = DEV_GROUP_TTY;
    if (vfs_attach(dev, node) != 0) return NULL;
    return node;
}

static struct vfs_node *attach_device(struct vfs_node *dev, const char *name, uint32_t flags,
                                      uint32_t mode, vfs_read_fn read, vfs_write_fn write,
                                      vfs_ready_fn ready) {
    struct vfs_node *node = vfs_alloc_node(name, flags);
    if (!node) return NULL;
    node->mode = mode;
    node->read = read;
    node->write = write;
    node->read_ready = ready;
    if (vfs_attach(dev, node) != 0) return NULL;
    return node;
}

void devfs_add_block(int index) {
    const struct block_device *device = block_device_at(index);
    struct vfs_node *dev = vfs_lookup("/dev");
    if (!device || !dev) return;
    // Already there: a disc changed, and the node resolves to its new size.
    struct vfs_node *existing = vfs_find_entry(dev, device->dev_name);
    if (existing) {
        existing->length = device->sectors * BLOCK_SECTOR_SIZE;
        return;
    }
    struct vfs_node *disk = attach_device(dev, device->dev_name, VFS_BLOCKDEVICE, 0660, disk_read,
                                          device->write ? disk_write : NULL, NULL);
    if (!disk) return;
    disk->length = device->sectors * BLOCK_SECTOR_SIZE;
    disk->ioctl = disk_ioctl;
    disk->gid = DEV_GROUP_DISK;
    disk->dev_major = device->major;
    disk->dev_minor = device->minor;
}

static void sound_node_name(char *out, const char *prefix, unsigned card, const char *suffix) {
    size_t at = 0;
    for (; prefix[at]; at++) out[at] = prefix[at];
    if (card >= 10U) out[at++] = (char)('0' + card / 10U);
    out[at++] = (char)('0' + card % 10U);
    for (size_t index = 0; suffix[index]; index++) out[at++] = suffix[index];
    out[at] = '\0';
}

static void publish_sound_node(struct vfs_node *snd, const char *name, uint32_t minor, int pcm) {
    if (vfs_find_entry(snd, name)) return;
    struct vfs_node *node = attach_device(snd, name, VFS_CHARDEVICE, 0660, NULL, NULL, NULL);
    if (!node) return;
    node->dev_major = DEV_MAJOR_SOUND;
    node->dev_minor = minor;
    node->gid = DEV_GROUP_AUDIO;
    node->file_ops = pcm ? sound_pcm_file_ops() : sound_control_file_ops();
    if (pcm) node->mmap = sound_pcm_mmap;
}

void devfs_publish_sound(unsigned card, int playback, int capture) {
    struct vfs_node *snd = vfs_mkdir_p("/dev/snd");
    if (!snd) return;
    char name[24];
    sound_node_name(name, "controlC", card, "");
    publish_sound_node(snd, name, card * 32U, 0);
    if (playback) {
        sound_node_name(name, "pcmC", card, "D0p");
        publish_sound_node(snd, name, card * 32U + 16U, 1);
    }
    if (capture) {
        sound_node_name(name, "pcmC", card, "D0c");
        publish_sound_node(snd, name, card * 32U + 24U, 1);
    }
}

void devfs_publish_sound_timer(void) {
    struct vfs_node *snd = vfs_mkdir_p("/dev/snd");
    if (!snd || vfs_find_entry(snd, "timer")) return;
    struct vfs_node *node = attach_device(snd, "timer", VFS_CHARDEVICE, 0660, NULL, NULL, NULL);
    if (!node) return;
    node->dev_major = DEV_MAJOR_SOUND;
    node->dev_minor = 33;
    node->gid = DEV_GROUP_AUDIO;
    node->file_ops = sound_timer_file_ops();
}

void devfs_remove_sound(unsigned card) {
    struct vfs_node *snd = vfs_lookup("/dev/snd");
    if (!snd) return;
    static const char *const suffixes[] = {"", "D0p", "D0c"};
    for (unsigned index = 0; index < 3U; index++) {
        char name[24];
        sound_node_name(name, index ? "pcmC" : "controlC", card, suffixes[index]);
        struct vfs_node *node = vfs_find_entry(snd, name);
        if (node) (void)vfs_detach_child(snd, node);
    }
}

void devfs_publish_render_node(int present) {
    struct vfs_node *dri = vfs_lookup("/dev/dri");
    if (!dri) return;
    struct vfs_node *render = vfs_find_entry(dri, "renderD128");
    if (!present) {
        if (render) (void)vfs_detach_child(dri, render);
        return;
    }
    if (render) return;
    render = attach_device(dri, "renderD128", VFS_CHARDEVICE, 0666, drm_device_read, NULL,
                           drm_device_read_ready);
    if (!render) return;
    render->dev_major = DEV_MAJOR_DRM;
    render->dev_minor = DEV_MINOR_DRM_RENDER0;
    render->gid = DEV_GROUP_VIDEO;
    render->file_ioctl = drm_file_ioctl;
    render->mmap = drm_device_mmap;
    render->open = drm_device_open;
    render->close = drm_device_close;
}

void devfs_init(void) {
    struct vfs_node *dev = vfs_mkdir_p("/dev");
    if (!dev) return;
    vfs_mount_builtin("devtmpfs", "/dev", "devtmpfs", dev);
    pty_init();

    (void)attach_terminal(dev, "console", VT_NODE_ACTIVE, DEV_MAJOR_TTYAUX,
                          DEV_MINOR_TTYAUX_CONSOLE);
    (void)attach_terminal(dev, "tty0", VT_NODE_ACTIVE, DEV_MAJOR_TTY, 0);
    (void)attach_terminal(dev, "tty", VT_NODE_CURRENT, DEV_MAJOR_TTYAUX, DEV_MINOR_TTYAUX_CURRENT);
    for (unsigned index = 1U; index <= VT_COUNT; index++) {
        char name[8];
        name[0] = 't';
        name[1] = 't';
        name[2] = 'y';
        if (index < 10U) {
            name[3] = (char)('0' + index);
            name[4] = 0;
        } else {
            name[3] = (char)('0' + index / 10U);
            name[4] = (char)('0' + index % 10U);
            name[5] = 0;
        }
        (void)attach_terminal(dev, name, index, DEV_MAJOR_TTY, index);
    }

    // What udev or the init scripts make on Linux, and Tulpar has neither.
    (void)vfs_attach_symlink(dev, "fd", "/proc/self/fd");
    (void)vfs_attach_symlink(dev, "stdin", "/proc/self/fd/0");
    (void)vfs_attach_symlink(dev, "stdout", "/proc/self/fd/1");
    (void)vfs_attach_symlink(dev, "stderr", "/proc/self/fd/2");

    struct vfs_node *stateless[3];
    stateless[0] =
        attach_device(dev, "null", VFS_CHARDEVICE, 0666, null_read, discard_write, always_ready);
    stateless[1] =
        attach_device(dev, "zero", VFS_CHARDEVICE, 0666, zero_read, discard_write, always_ready);
    stateless[2] =
        attach_device(dev, "full", VFS_CHARDEVICE, 0666, zero_read, full_write, always_ready);
    for (unsigned index = 0; index < 3U; index++)
        if (stateless[index]) stateless[index]->stateless = 1U;
    struct vfs_node *mem[6] = {stateless[0], stateless[1], stateless[2]};
    mem[3] = attach_device(dev, "random", VFS_CHARDEVICE, 0666, random_read, random_write,
                           random_ready);
    mem[4] = attach_device(dev, "urandom", VFS_CHARDEVICE, 0666, random_read, random_write,
                           random_ready);
    mem[5] = attach_device(dev, "kmsg", VFS_CHARDEVICE, 0600, kmsg_read, kmsg_write, kmsg_ready);
    /* glibc's daemon() refuses a /dev/null that is not 1:3. */
    static const uint32_t mem_minor[6] = {DEV_MINOR_MEM_NULL,   DEV_MINOR_MEM_ZERO,
                                          DEV_MINOR_MEM_FULL,   DEV_MINOR_MEM_RANDOM,
                                          DEV_MINOR_MEM_URANDOM, DEV_MINOR_MEM_KMSG};
    for (unsigned index = 0; index < 6U; index++) {
        if (!mem[index]) continue;
        mem[index]->dev_major = DEV_MAJOR_MEM;
        mem[index]->dev_minor = mem_minor[index];
    }

    struct vfs_node *rtc =
        attach_device(dev, "rtc", VFS_CHARDEVICE, 0660, rtc_read, NULL, always_ready);
    if (rtc) rtc->ioctl = rtc_ioctl;

    for (int index = 0; index < block_device_count(); index++) devfs_add_block(index);

    if (framebuffer_available()) {
        struct vfs_node *fb = attach_device(dev, "fb0", VFS_CHARDEVICE | VFS_FRAMEBUFFER, 0660,
                                            NULL, NULL, always_ready);
        if (fb) {
            fb->length = framebuffer_byte_length();
            fb->mmap = framebuffer_device_mmap;
            fb->gid = DEV_GROUP_VIDEO;
        }
    }

    drm_init();
    if (drm_available()) {
        struct vfs_node *dri = vfs_mkdir_p("/dev/dri");
        if (dri) {
            struct vfs_node *card = attach_device(dri, "card0", VFS_CHARDEVICE, 0660,
                                                  drm_device_read, NULL, drm_device_read_ready);
            if (card) {
                card->dev_major = DEV_MAJOR_DRM;
                card->dev_minor = DEV_MINOR_DRM_CARD0;
                card->gid = DEV_GROUP_VIDEO;
                card->file_ioctl = drm_file_ioctl;
                card->mmap = drm_device_mmap;
                card->open = drm_device_open;
                card->close = drm_device_close;
            }

            devfs_publish_render_node(virtgpu_virgl_available() || drm_render_driver());
        }
    }

    struct vfs_node *input = vfs_mkdir_p("/dev/input");
    if (input) {
        struct vfs_node *keyboard = attach_device(input, "keyboard", VFS_CHARDEVICE, 0440,
                                                  keyboard_read, NULL, keyboard_ready);
        if (keyboard) {
            keyboard->open = keyboard_open;
            keyboard->close = keyboard_close;
        }

        struct vfs_node *event0 = attach_device(input, "event0", VFS_CHARDEVICE | VFS_INPUTDEVICE,
                                                0660, NULL, NULL, NULL);
        if (event0) {
            event0->data = (void *)(uintptr_t)TUNIX_INPUT_DEVICE_KEYBOARD;
            event0->ioctl = input_event_ioctl;
            event0->dev_major = DEV_MAJOR_INPUT;
            event0->dev_minor = DEV_MINOR_INPUT_EVENT_BASE + 0U;
            event0->gid = DEV_GROUP_INPUT;
        }

        struct vfs_node *event1 = attach_device(input, "event1", VFS_CHARDEVICE | VFS_INPUTDEVICE,
                                                0660, NULL, NULL, NULL);
        if (event1) {
            event1->data = (void *)(uintptr_t)TUNIX_INPUT_DEVICE_MOUSE;
            event1->ioctl = input_event_ioctl;
            event1->dev_major = DEV_MAJOR_INPUT;
            event1->dev_minor = DEV_MINOR_INPUT_EVENT_BASE + 1U;
            event1->gid = DEV_GROUP_INPUT;
        }
        struct vfs_node *event2 = attach_device(input, "event2", VFS_CHARDEVICE | VFS_INPUTDEVICE,
                                                0660, NULL, NULL, NULL);
        if (event2) {
            event2->data = (void *)(uintptr_t)TUNIX_INPUT_DEVICE_TABLET;
            event2->ioctl = input_event_ioctl;
            event2->dev_major = DEV_MAJOR_INPUT;
            event2->dev_minor = DEV_MINOR_INPUT_EVENT_BASE + 2U;
            event2->gid = DEV_GROUP_INPUT;
        }
        struct vfs_node *event3 = attach_device(input, "event3", VFS_CHARDEVICE | VFS_INPUTDEVICE,
                                                0660, NULL, NULL, NULL);
        if (event3) {
            event3->data = (void *)(uintptr_t)TUNIX_INPUT_DEVICE_POWER;
            event3->ioctl = input_event_ioctl;
            event3->dev_major = DEV_MAJOR_INPUT;
            event3->dev_minor = DEV_MINOR_INPUT_EVENT_BASE + 3U;
            event3->gid = DEV_GROUP_INPUT;
        }
        (void)vfs_create_symlink("/dev/input/mouse0", "/dev/input/event1", 0);
    }
    (void)vfs_create_symlink("/dev/rtc0", "/dev/rtc", 0);

    struct vfs_node *shm = vfs_mkdir_p("/dev/shm");
    if (shm) {
        shm->mode = 01777;
        shm->flags |= VFS_VOLATILE;
        vfs_mount_builtin("shm", "/dev/shm", "tmpfs", shm);
    }

    const struct block_device *root = block_root();
    if (root) {
        char target[5 + BLOCK_NAME_BYTES] = "/dev/";
        memcpy(target + 5, root->dev_name, sizeof root->dev_name);
        (void)vfs_create_symlink("/dev/root", target, 0);
    }
}
