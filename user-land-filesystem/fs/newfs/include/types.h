#ifndef _TYPES_H_
#define _TYPES_H_

#define MAX_NAME_LEN    128     

struct custom_options {
	const char*        device;
};

// 全局内存态超级块：保存磁盘布局和本次挂载使用的缓存指针。
struct newfs_super {
    uint32_t magic;
    int      fd;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t inode_bitmap_start; // inode 位图起始逻辑块：1。
    uint32_t data_bitmap_start;  // 数据位图起始逻辑块：2。
    uint32_t inode_start;        // inode 区起始逻辑块：3。
    uint32_t data_start;         // 数据区起始逻辑块：8。
    struct newfs_inode *inodes;
    uint8_t *inode_bitmap;
    uint8_t *data_bitmap;
};

// inode 不保存文件名；目录项通过 ino 引用它。
struct newfs_inode {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    uint32_t blocks[6]; // 六个直接数据块号；0 表示尚未分配。
};

// 目录的数据块保存子项的名字、inode 编号与类型。
struct newfs_dentry {
    char     name[MAX_NAME_LEN];
    uint32_t ino;
    uint32_t type;
};

#endif /* _TYPES_H_ */
