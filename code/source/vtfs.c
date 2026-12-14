#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/mnt_idmapping.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/string.h>

#define MODULE_NAME "vtfs"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("secs-dev");
MODULE_DESCRIPTION("A simple FS kernel module");

#define LOG(fmt, ...) pr_info("[" MODULE_NAME "]: " fmt, ##__VA_ARGS__)

static struct inode_operations vtfs_inode_ops;
static struct file_operations vtfs_dir_ops;
static struct file_operations vtfs_file_ops = {};

static unsigned int mask = 0;

static struct inode *vtfs_get_inode(
    struct super_block *sb,
    const struct inode *dir,
    umode_t mode,
    int i_ino
) {
  struct inode *inode = new_inode(sb);
  if (inode != NULL) {
    inode_init_owner(&nop_mnt_idmap, inode, dir, mode);
    inode->i_ino = i_ino;
    if (S_ISDIR(mode)) {
      inode->i_op = &vtfs_inode_ops;
      inode->i_fop = &vtfs_dir_ops;
    } else if (S_ISREG(mode)) {
      inode->i_op = &vtfs_inode_ops;
      inode->i_fop = &vtfs_file_ops;
    }
  }
  return inode;
}

static struct dentry *vtfs_lookup(
    struct inode *parent_inode,
    struct dentry *child_dentry,
    unsigned int flag
) {
  ino_t parent_ino = parent_inode->i_ino;
  const char *name = child_dentry->d_name.name;

  if (parent_ino == 1000 && strcmp(name, "test.txt") == 0 && (mask & 1)) {
    struct inode *inode =
        vtfs_get_inode(parent_inode->i_sb, parent_inode, S_IFREG | 0777, 101);
    d_add(child_dentry, inode);
  } else if (parent_ino == 1000 && strcmp(name, "new_file.txt") == 0 && (mask & 2)) {
    struct inode *inode =
        vtfs_get_inode(parent_inode->i_sb, parent_inode, S_IFREG | 0777, 102);
    d_add(child_dentry, inode);
  } else {
    d_add(child_dentry, NULL);
  }
  return NULL;
}

static int vtfs_create(
    struct mnt_idmap *idmap,
    struct inode *parent_inode,
    struct dentry *child_dentry,
    umode_t mode,
    bool excl
) {
  ino_t parent_ino = parent_inode->i_ino;
  const char *name = child_dentry->d_name.name;

  if (parent_ino == 1000 && strcmp(name, "test.txt") == 0) {
    struct inode *inode =
        vtfs_get_inode(parent_inode->i_sb, parent_inode, S_IFREG | 0777, 101);
    if (!inode)
      return -ENOMEM;
    d_instantiate(child_dentry, inode);
    mask |= 1;
    return 0;
  } else if (parent_ino == 1000 && strcmp(name, "new_file.txt") == 0) {
    struct inode *inode =
        vtfs_get_inode(parent_inode->i_sb, parent_inode, S_IFREG | 0777, 102);
    if (!inode)
      return -ENOMEM;
    d_instantiate(child_dentry, inode);
    mask |= 2;
    return 0;
  }
  return -EPERM;
}

static int vtfs_unlink(struct inode *parent_inode, struct dentry *child_dentry) {
  ino_t parent_ino = parent_inode->i_ino;
  const char *name = child_dentry->d_name.name;

  if (parent_ino == 1000 && strcmp(name, "test.txt") == 0) {
    mask &= ~1;
    return simple_unlink(parent_inode, child_dentry);
  } else if (parent_ino == 1000 && strcmp(name, "new_file.txt") == 0) {
    mask &= ~2;
    return simple_unlink(parent_inode, child_dentry);
  }
  return -ENOENT;
}

static int vtfs_iterate_shared(struct file *filp, struct dir_context *ctx) {
  struct inode *inode = file_inode(filp);

  if (!dir_emit_dots(filp, ctx))
    return 0;

  if (inode->i_ino == 1000) {
    if (ctx->pos == 2) {
      if (mask & 1) {
        if (!dir_emit(ctx, "test.txt", 8, 101, DT_REG))
          return 0;
      }
      ctx->pos++;
    }
    if (ctx->pos == 3) {
      if (mask & 2) {
        if (!dir_emit(ctx, "new_file.txt", 12, 102, DT_REG))
          return 0;
      }
      ctx->pos++;
    }
  }
  return 0;
}

static struct inode_operations vtfs_inode_ops = {
    .lookup = vtfs_lookup,
    .create = vtfs_create,
    .unlink = vtfs_unlink,
};

static struct file_operations vtfs_dir_ops = {
    .iterate_shared = vtfs_iterate_shared,
};

static int vtfs_fill_super(struct super_block *sb, void *data, int silent) {
  struct inode *inode = vtfs_get_inode(sb, NULL, S_IFDIR | 0777, 1000);

  mask = 0;
  sb->s_root = d_make_root(inode);
  if (sb->s_root == NULL) {
    return -ENOMEM;
  }

  LOG("Superblock filled, root ino=1000\n");
  return 0;
}

static struct dentry *vtfs_mount(
    struct file_system_type *fs_type,
    int flags,
    const char *token,
    void *data
) {
  struct dentry *ret = mount_nodev(fs_type, flags, data, vtfs_fill_super);
  if (IS_ERR(ret)) {
    pr_err("[" MODULE_NAME "]: Can't mount file system\n");
  } else {
    LOG("Mounted successfully (token=%s)\n", token ? token : "none");
  }
  return ret;
}

static void vtfs_kill_sb(struct super_block *sb) {
  kill_anon_super(sb);
  LOG("vtfs super block is destroyed. Unmount successfully.\n");
}

static struct file_system_type vtfs_fs_type = {
    .owner = THIS_MODULE,
    .name = "vtfs",
    .mount = vtfs_mount,
    .kill_sb = vtfs_kill_sb,
};

static int __init vtfs_init(void) {
  int err = register_filesystem(&vtfs_fs_type);
  if (err) {
    pr_err("[" MODULE_NAME "]: Failed to register filesystem: %d\n", err);
    return err;
  }
  LOG("VTFS joined the kernel\n");
  return 0;
}

static void __exit vtfs_exit(void) {
  unregister_filesystem(&vtfs_fs_type);
  LOG("VTFS left the kernel\n");
}

module_init(vtfs_init);
module_exit(vtfs_exit);