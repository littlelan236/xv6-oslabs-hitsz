#define _XOPEN_SOURCE 700

#include "newfs.h"
#include "bonus.h"
#include <sys/stat.h>
#include <time.h>
#include <linux/limits.h>

#define OPTION(t, p) { t, offsetof(struct custom_options, p), 1 }
#define TYPE_FILE 1
#define TYPE_DIR 2
#define INODE_COUNT 128
// 128 个 36B inode 共 4608B，向上取整占 5 个逻辑块。
#define INODE_BYTES (INODE_COUNT * sizeof(struct newfs_inode))
#define INODE_BLOCKS ((INODE_BYTES + 1023) / 1024)
#define ROOT_INO 0

static const struct fuse_opt option_spec[] = {
    OPTION("--device=%s", device),
    FUSE_OPT_END
};

// FUSE 设备参数和本次挂载共享的内存态超级块。
struct custom_options newfs_options;
struct newfs_super super;
// 每个目录 inode 对应一份目录项缓存，路径查找直接访问该缓存。
static struct newfs_dentry *dir_cache[INODE_COUNT];
static uint32_t dir_cache_count[INODE_COUNT];
static int bit_used(const uint8_t *map, uint32_t index) {
    // 先定位字节，再定位字节中的 bit，读取资源占用状态。
    return (map[index / 8] >> (index % 8)) & 1;
}

static void bit_set(uint8_t *map, uint32_t index, int used) {
    // used 为 1 表示占用，为 0 表示释放资源。
    uint8_t mask = 1u << (index % 8);
    if (used) map[index / 8] |= mask;
    else map[index / 8] &= ~mask;
}

void *newfs_init(struct fuse_conn_info *);
void newfs_destroy(void *);
int newfs_mkdir(const char *, mode_t);
int newfs_getattr(const char *, struct stat *);
int newfs_readdir(const char *, void *, fuse_fill_dir_t, off_t, struct fuse_file_info *);
int newfs_mknod(const char *, mode_t, dev_t);
int newfs_read(const char *, char *, size_t, off_t, struct fuse_file_info *);
int newfs_write(const char *, const char *, size_t, off_t, struct fuse_file_info *);
int newfs_utimens(const char *, const struct timespec[2]);
int newfs_opendir(const char *, struct fuse_file_info *);
int newfs_access(const char *, int);
// 将 Linux/FUSE 请求分发给下方实现的回调函数。
static struct fuse_operations operations = {
    .init = newfs_init,
    .destroy = newfs_destroy,
    .mkdir = newfs_mkdir,
    .getattr = newfs_getattr,
    .readdir = newfs_readdir,
    .mknod = newfs_mknod,
    .read = newfs_read,
    .write = newfs_write,
    .utimens = newfs_utimens,
    .opendir = newfs_opendir,
    .access = newfs_access,
};


static int read_block(uint32_t block, void *buf) {
    // 文件系统逻辑块为 1024B，底层驱动每次只能读 512B。
    if (ddriver_seek(super.fd, (off_t)block * super.block_size, SEEK_SET) < 0) return -EIO;
    for (uint32_t off = 0; off < super.block_size; off += 512)
        if (ddriver_read(super.fd, (char *)buf + off, 512) < 0) return -EIO;
    return 0;
}

static int write_block(uint32_t block, void *buf) {
    // 将一个逻辑块拆成两次底层 IO 写回模拟磁盘。
    if (ddriver_seek(super.fd, (off_t)block * super.block_size, SEEK_SET) < 0) return -EIO;
    for (uint32_t off = 0; off < super.block_size; off += 512)
        if (ddriver_write(super.fd, (char *)buf + off, 512) < 0) return -EIO;
    return 0;
}

static int persist_inode_bitmap(void) {
    // inode 位图固定占用一个逻辑块，整块写回。
    char block[1024] = {0};
    memcpy(block, super.inode_bitmap, 1024);
    return write_block(super.inode_bitmap_start, block);
}

static int persist_data_bitmap(void) {
    // 数据位图下标是相对数据区的编号，而非绝对磁盘块号。
    return write_block(super.data_bitmap_start, super.data_bitmap);
}

static int persist_inodes(void) {
    // inode 数组连续存放，写回时按逻辑块逐块处理。
    char block[1024];
    for (uint32_t i = 0; i < INODE_BLOCKS; i++) {
        memset(block, 0, sizeof(block));
        size_t offset = (size_t)i * sizeof(block);
        size_t count = INODE_BYTES - offset;
        if (count > sizeof(block)) count = sizeof(block);
        memcpy(block, (char *)super.inodes + offset, count);
        if (write_block(super.inode_start + i, block) < 0) return -EIO;
    }
    return 0;
}

static int write_dir_entries(struct newfs_inode *dir, struct newfs_dentry *entries,
                             uint32_t count) {
    // 写回父目录的完整目录项数组，并同步目录缓存。
    uint32_t per_block = 1024 / sizeof(*entries);
    uint32_t needed = (count + per_block - 1) / per_block;
    uint32_t allocated[6], allocated_count = 0;
    // 保存旧 inode，失败时恢复目录的数据块指针和大小。
    struct newfs_inode original = *dir;
    if (needed > 6) return -ENOSPC;
    for (uint32_t i = 0; i < needed; i++) {
        if (dir->blocks[i] == 0) {
            uint32_t b;
            for (b = 0; b < super.total_blocks - super.data_start; b++)
                if (!bit_used(super.data_bitmap, b)) break;
            if (b == super.total_blocks - super.data_start) goto rollback;
            bit_set(super.data_bitmap, b, 1);
            dir->blocks[i] = super.data_start + b; // 转换成绝对逻辑块号。
            allocated[allocated_count++] = b;
        }
        // 每块最多装七个目录项；块尾空隙清零，不跨块拆分目录项。
        char block[1024] = {0};
        uint32_t n = count - i * per_block;
        if (n > per_block) n = per_block;
        memcpy(block, entries + i * per_block, n * sizeof(*entries));
        if (write_block(dir->blocks[i], block) < 0) goto rollback;
    }
    // 成功写盘后替换内存缓存，并记录有效目录项字节数。
    dir->size = count * sizeof(*entries);
    struct newfs_dentry *cached = realloc(dir_cache[dir->ino], count * sizeof(*entries));
    if (!cached && count) goto rollback;
    dir_cache[dir->ino] = cached;
    if (count) memcpy(cached, entries, count * sizeof(*entries));
    dir_cache_count[dir->ino] = count;
    if (persist_data_bitmap() < 0 || persist_inodes() < 0) goto rollback;
    return 0;
rollback:
    // 撤销本次新分配的块和 inode 改动；不提供完整的断电事务保证。
    for (uint32_t i = 0; i < allocated_count; i++) bit_set(super.data_bitmap, allocated[i], 0);
    *dir = original;
    persist_data_bitmap();
    persist_inodes();
    return -EIO;
}

static struct newfs_inode *find_inode(uint32_t ino) {
    // 同时检查编号范围和分配位，拒绝访问空闲 inode。
    if (ino >= INODE_COUNT || !bit_used(super.inode_bitmap, ino)) return NULL;
    return &super.inodes[ino];
}

static struct newfs_inode *lookup_child(struct newfs_inode *dir, const char *name) {
    // 目录项提供 name 到 ino 的映射，再通过编号取内存 inode。
    if (!dir || dir->type != TYPE_DIR) return NULL;
    for (uint32_t i = 0; i < dir_cache_count[dir->ino]; i++)
        if (strncmp(dir_cache[dir->ino][i].name, name, MAX_NAME_LEN) == 0)
            return find_inode(dir_cache[dir->ino][i].ino);
    return NULL;
}

static int resolve_path(const char *path, struct newfs_inode **result) {
    // 从根 inode 开始，按路径分量逐级查找目录项。
    if (!path || path[0] != '/') return -ENOENT;
    struct newfs_inode *cur = find_inode(ROOT_INO);
    if (!cur) return -EIO;
    char copy[PATH_MAX];
    if (strlen(path) >= sizeof(copy)) return -ENAMETOOLONG;
    strcpy(copy, path);
    char *save = NULL;
    char *part = strtok_r(copy, "/", &save);
    while (part) {
        cur = lookup_child(cur, part);
        if (!cur) return -ENOENT;
        part = strtok_r(NULL, "/", &save);
    }
    *result = cur;
    return 0;
}

static int resolve_parent(const char *path, struct newfs_inode **parent, char name[MAX_NAME_LEN]) {
    // 将创建路径拆成最后一级名字和父目录路径。
    if (!path || path[0] != '/' || strlen(path) >= PATH_MAX) return -EINVAL;
    char copy[PATH_MAX];
    strcpy(copy, path);
    size_t len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/') copy[--len] = '\0';
    char *slash = strrchr(copy, '/');
    if (!slash || !slash[1] || strlen(slash + 1) >= MAX_NAME_LEN) return -EINVAL;
    strcpy(name, slash + 1);
    if (slash == copy) return resolve_path("/", parent);
    *slash = '\0';
    return resolve_path(copy, parent);
}

static int create_node(const char *path, uint32_t type) {
    // mkdir 和 mknod 共用创建流程，只通过 type 区分对象类型。
    struct newfs_inode *parent;
    char name[MAX_NAME_LEN];
    int ret = resolve_parent(path, &parent, name);
    if (ret < 0) return ret;
    if (!parent || parent->type != TYPE_DIR) return -ENOTDIR;
    if (lookup_child(parent, name)) return -EEXIST;

    // 扫描 inode 位图，为新文件或目录寻找空闲编号。
    uint32_t ino;
    for (ino = 0; ino < INODE_COUNT; ino++) if (!bit_used(super.inode_bitmap, ino)) break;
    if (ino == INODE_COUNT) return -ENOSPC;

    // 预检查父目录容量及新增目录项所需的数据块数量。
    uint32_t count = parent->size / sizeof(struct newfs_dentry);
    uint32_t capacity = 6 * (1024 / sizeof(struct newfs_dentry));
    if (count >= capacity) return -ENOSPC;
    uint32_t blocks_needed = (count + 1 + (1024 / sizeof(struct newfs_dentry)) - 1) /
                             (1024 / sizeof(struct newfs_dentry));
    uint32_t blocks_have = 0;
    for (uint32_t i = 0; i < 6; i++) if (parent->blocks[i]) blocks_have++;
    if (blocks_needed > blocks_have) {
        uint32_t free_blocks = 0;
        for (uint32_t i = 0; i < super.total_blocks - super.data_start; i++)
            if (!bit_used(super.data_bitmap, i)) free_blocks++;
        if (free_blocks < blocks_needed - blocks_have) return -ENOSPC;
    }
    // 构造“旧目录项 + 新目录项”的完整数组，calloc 保留字符串末尾零。
    struct newfs_dentry *entries = calloc(count + 1, sizeof(*entries));
    if (!entries) return -ENOMEM;
    if (count) memcpy(entries, dir_cache[parent->ino], count * sizeof(*entries));
    strncpy(entries[count].name, name, MAX_NAME_LEN - 1);
    entries[count].ino = ino;
    entries[count].type = type;

    bit_set(super.inode_bitmap, ino, 1);
    super.inodes[ino] = (struct newfs_inode){.ino = ino, .type = type};
    // 新 inode 和父目录内容都需要持久化，失败时释放新 inode。
    ret = persist_inode_bitmap();
    if (ret == 0) ret = write_dir_entries(parent, entries, count + 1);
    free(entries);
    if (ret < 0) {
        bit_set(super.inode_bitmap, ino, 0);
        memset(&super.inodes[ino], 0, sizeof(super.inodes[ino]));
        persist_inode_bitmap();
        persist_inodes();
    }
    return ret;
}

static int format_fs(void) {
    // 空磁盘首次挂载时建立固定布局并初始化根 inode。
    // 块 0 为超级块，1/2 为两份位图，3~7 为 inode 区，8 起为数据区。
    super.inode_bitmap_start = 1;
    super.data_bitmap_start = 2;
    super.inode_start = 3;
    super.data_start = 3 + INODE_BLOCKS;
    super.inode_bitmap = calloc(1, 1024);
    super.data_bitmap = calloc(1, 1024);
    super.inodes = calloc(INODE_COUNT, sizeof(*super.inodes));
    if (!super.inode_bitmap || !super.data_bitmap || !super.inodes) return -ENOMEM;
    // 根目录固定占用 inode 0；空目录暂不申请数据块。
    bit_set(super.inode_bitmap, ROOT_INO, 1);
    super.inodes[ROOT_INO] = (struct newfs_inode){.ino = ROOT_INO, .type = TYPE_DIR};
    char block[1024] = {0};
    // 仅保存首个指针之前的字段，不把进程内存地址写入磁盘。
    memcpy(block, &super, offsetof(struct newfs_super, inodes));
    int ret = write_block(0, block);
    if (ret == 0) ret = persist_inode_bitmap();
    if (ret == 0) ret = persist_data_bitmap();
    if (ret == 0) ret = persist_inodes();
    return ret;
}

void* newfs_init(struct fuse_conn_info *conn_info) {
    // 打开设备后，根据块 0 的幻数选择格式化或恢复内存状态。
    (void)conn_info;
    memset(&super, 0, sizeof(super));
    super.fd = ddriver_open((char *)newfs_options.device);
    if (super.fd < 0) return (void *)(intptr_t)super.fd;
    super.block_size = 1024;
    super.total_blocks = (4 * 1024 * 1024) / super.block_size;
    super.inode_count = INODE_COUNT;
    char block[1024];
    if (read_block(0, block) < 0) return (void *)(intptr_t)-EIO;
    uint32_t magic;
    memcpy(&magic, block, sizeof(magic));
    // 已有文件系统：恢复布局、位图、inode 表及各目录缓存。
    if (magic == NEWFS_MAGIC) {
        memcpy(&super, block, offsetof(struct newfs_super, inodes));
        super.block_size = 1024;
        super.total_blocks = 4096;
        super.inode_count = INODE_COUNT;
        super.inode_bitmap = calloc(1, 1024);
        super.data_bitmap = calloc(1, 1024);
        super.inodes = calloc(INODE_COUNT, sizeof(*super.inodes));
        if (!super.inode_bitmap || !super.data_bitmap || !super.inodes) goto init_nomem;
        if (read_block(super.inode_bitmap_start, block) < 0) goto init_ioerr;
        memcpy(super.inode_bitmap, block, 1024);
        if (read_block(super.data_bitmap_start, super.data_bitmap) < 0) goto init_ioerr;
        // 分块恢复 inode 数组，末块只复制剩余有效字节。
        for (uint32_t i = 0; i < INODE_BLOCKS; i++) {
            if (read_block(super.inode_start + i, block) < 0) goto init_ioerr;
            size_t offset = (size_t)i * sizeof(block);
            size_t count = INODE_BYTES - offset;
            if (count > sizeof(block)) count = sizeof(block);
            memcpy((char *)super.inodes + offset, block, count);
        }
        memset(dir_cache, 0, sizeof(dir_cache));
        memset(dir_cache_count, 0, sizeof(dir_cache_count));
        // 扫描目录 inode，把磁盘目录项恢复为紧凑的内存数组。
        for (uint32_t ino = 0; ino < INODE_COUNT; ino++) {
            struct newfs_inode *dir = find_inode(ino);
            if (!dir || dir->type != TYPE_DIR) continue;
            uint32_t entries_count = dir->size / sizeof(struct newfs_dentry);
            if (!entries_count) continue;
            dir_cache[ino] = calloc(entries_count, sizeof(struct newfs_dentry));
            if (!dir_cache[ino]) goto init_nomem;
            dir_cache_count[ino] = entries_count;
            uint32_t copied = 0, per_block = 1024 / sizeof(struct newfs_dentry);
            while (copied < entries_count) {
                char entries_block[1024];
                if (!dir->blocks[copied / per_block] ||
                    read_block(dir->blocks[copied / per_block], entries_block) < 0)
                    goto init_ioerr;
                uint32_t n = entries_count - copied;
                if (n > per_block) n = per_block;
                memcpy(dir_cache[ino] + copied, entries_block, n * sizeof(struct newfs_dentry));
                copied += n;
            }
        }
        return &super;
    }
    // 幻数不匹配说明需要首次格式化。
    super.magic = NEWFS_MAGIC;
    int ret = format_fs();
    if (ret < 0) {
        newfs_destroy(NULL);
        return (void *)(intptr_t)ret;
    }
    return &super;

init_nomem:
    // 统一释放挂载过程中已申请的资源。
    newfs_destroy(NULL);
    return (void *)(intptr_t)-ENOMEM;
init_ioerr:
    newfs_destroy(NULL);
    return (void *)(intptr_t)-EIO;
}

void newfs_destroy(void *p) {
    // 卸载时关闭设备并释放本次挂载申请的动态内存。
    (void)p;
    if (super.fd >= 0) ddriver_close(super.fd);
    free(super.inodes);
    free(super.inode_bitmap);
    free(super.data_bitmap);
    for (uint32_t i = 0; i < INODE_COUNT; i++) {
        free(dir_cache[i]);
        dir_cache[i] = NULL;
        dir_cache_count[i] = 0;
    }
}

int newfs_mkdir(const char *path, mode_t mode) {
    // 忽略权限参数，以目录类型调用共同创建函数。
    (void)mode;
    return create_node(path, TYPE_DIR);
}

int newfs_mknod(const char *path, mode_t mode, dev_t dev) {
    // 必做部分只创建普通空文件，不分配文件内容块。
    (void)mode;
    (void)dev;
    return create_node(path, TYPE_FILE);
}

int newfs_getattr(const char *path, struct stat *st) {
    // 根据内部 inode 临时构造 FUSE/Linux 使用的 stat 结构。
    memset(st, 0, sizeof(*st));
    struct newfs_inode *inode;
    int ret = resolve_path(path, &inode);
    if (ret < 0) return ret;
    // 对外 inode 编号从 1 开始；类型来自 inode，权限统一为 0777。
    st->st_ino = inode->ino + 1;
    st->st_mode = (inode->type == TYPE_DIR ? S_IFDIR : S_IFREG) | 0777;
    st->st_nlink = 1;
    st->st_size = inode->size;
    st->st_blksize = 1024;
    st->st_blocks = (inode->size + 511) / 512; // stat 的块计数单位是 512B。
    return 0;
}

int newfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                  struct fuse_file_info *fi) {
    // 只枚举当前目录的直接子项，不递归遍历后代目录。
    (void)offset;
    (void)fi;
    struct newfs_inode *dir;
    int ret = resolve_path(path, &dir);
    if (ret < 0) return ret;
    if (dir->type != TYPE_DIR) return -ENOTDIR;
    for (uint32_t i = 0; i < dir_cache_count[dir->ino]; i++)
        filler(buf, dir_cache[dir->ino][i].name, NULL, 0);
    return 0;
}

int newfs_utimens(const char *path, const struct timespec tv[2]) {
    // touch 会更新时间；此处仅验证文件存在，不持久化时间戳。
    (void)tv;
    struct newfs_inode *inode;
    return resolve_path(path, &inode);
}

int newfs_read(const char *path, char *buf, size_t size, off_t offset,
               struct fuse_file_info *fi) {
    // 普通文件读写属于附加题，必做部分暂不实现。
    (void)path; (void)buf; (void)size; (void)offset; (void)fi;
    return -ENOSYS;
}

int newfs_write(const char *path, const char *buf, size_t size, off_t offset,
                struct fuse_file_info *fi) {
    // 明确返回未实现，避免把未写入数据的操作误报为成功。
    (void)path; (void)buf; (void)offset; (void)fi;
    return -ENOSYS;
}

// 下列扩展接口保留占位；函数存在不代表已接入 FUSE 操作表。
int newfs_unlink(const char *path) { (void)path; return -ENOSYS; }
int newfs_rmdir(const char *path) { (void)path; return -ENOSYS; }
int newfs_rename(const char *from, const char *to) { (void)from; (void)to; return -ENOSYS; }
int newfs_open(const char *path, struct fuse_file_info *fi) { (void)path; (void)fi; return -ENOSYS; }
int newfs_opendir(const char *path, struct fuse_file_info *fi) { (void)path; (void)fi; return 0; }
int newfs_truncate(const char *path, off_t size) { (void)path; (void)size; return -ENOSYS; }
int newfs_access(const char *path, int type) { (void)type; struct newfs_inode *inode; return resolve_path(path, &inode); }

int main(int argc, char **argv) {
    // 设置默认磁盘路径，允许 --device 参数覆盖，再启动 FUSE 服务循环。
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    newfs_options.device = strdup("/home/lan236/ddriver");
    if (fuse_opt_parse(&args, &newfs_options, option_spec, NULL) == -1) return 1;
    // 框架接入附加题路由，普通路径仍由上述必做回调处理。
    int ret = bonus_register(&operations);
    if (ret < 0) return 1;
    ret = fuse_main(args.argc, args.argv, &operations, NULL);
    fuse_opt_free_args(&args);
    return ret;
}
