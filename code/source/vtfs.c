#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/minmax.h>
#include <linux/mnt_idmapping.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/mm.h>

#define MODULE_NAME "vtfs"
#define ROOT_INO 1000
#define MAX_NAME_LEN 255
#define MAX_RW_CHUNK (64 * 1024)

MODULE_LICENSE("GPL");
MODULE_AUTHOR("secs-dev");
MODULE_DESCRIPTION("A simple FS kernel module");

#define LOG(fmt, ...) pr_info("[" MODULE_NAME "]: " fmt, ##__VA_ARGS__)

/* =================== Хранилище в RAM (Части 6–9) =================== */

struct vtfs_node {
  ino_t ino;
  umode_t mode;
  unsigned int nlink;
  size_t size;
  char *data;
  struct list_head list;
};

struct vtfs_entry {
  ino_t parent_ino;
  char name[MAX_NAME_LEN + 1];
  struct vtfs_node *node;
  struct list_head list;
};

struct vtfs_node_meta {
  ino_t ino;
  umode_t mode;
  unsigned int nlink;
  size_t size;
};

static LIST_HEAD(vtfs_nodes);
static LIST_HEAD(vtfs_entries);
static DEFINE_MUTEX(vtfs_lock);
static ino_t next_ino = ROOT_INO + 1;

static struct vtfs_node *ram_find_node(ino_t ino) {
  struct vtfs_node *node;
  list_for_each_entry(node, &vtfs_nodes, list) {
    if (node->ino == ino)
      return node;
  }
  return NULL;
}

static struct vtfs_entry *ram_find_entry(ino_t parent_ino, const char *name) {
  struct vtfs_entry *entry;
  list_for_each_entry(entry, &vtfs_entries, list) {
    if (entry->parent_ino == parent_ino && strcmp(entry->name, name) == 0)
      return entry;
  }
  return NULL;
}

static bool ram_has_children(ino_t dir_ino) {
  struct vtfs_entry *entry;
  list_for_each_entry(entry, &vtfs_entries, list) {
    if (entry->parent_ino == dir_ino)
      return true;
  }
  return false;
}

static void ram_clear(void) {
  struct vtfs_entry *entry, *tmp_e;
  struct vtfs_node *node, *tmp_n;

  mutex_lock(&vtfs_lock);
  list_for_each_entry_safe(entry, tmp_e, &vtfs_entries, list) {
    list_del(&entry->list);
    kfree(entry);
  }
  list_for_each_entry_safe(node, tmp_n, &vtfs_nodes, list) {
    list_del(&node->list);
    kfree(node->data);
    kfree(node);
  }
  next_ino = ROOT_INO + 1;
  mutex_unlock(&vtfs_lock);
}

static int ram_init_root(struct vtfs_node_meta *out_meta) {
  struct vtfs_node *root;

  ram_clear();
  mutex_lock(&vtfs_lock);
  root = kzalloc(sizeof(*root), GFP_KERNEL);
  if (!root) {
    mutex_unlock(&vtfs_lock);
    return -ENOMEM;
  }
  root->ino = ROOT_INO;
  root->mode = S_IFDIR | 0777;
  root->nlink = 2;
  root->size = 0;
  root->data = NULL;
  list_add_tail(&root->list, &vtfs_nodes);

  out_meta->ino = root->ino;
  out_meta->mode = root->mode;
  out_meta->nlink = root->nlink;
  out_meta->size = root->size;
  mutex_unlock(&vtfs_lock);
  return 0;
}

static int ram_lookup(ino_t parent_ino, const char *name, struct vtfs_node_meta *out_meta) {
  struct vtfs_entry *entry;

  mutex_lock(&vtfs_lock);
  entry = ram_find_entry(parent_ino, name);
  if (!entry) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  out_meta->ino = entry->node->ino;
  out_meta->mode = entry->node->mode;
  out_meta->nlink = entry->node->nlink;
  out_meta->size = entry->node->size;
  mutex_unlock(&vtfs_lock);
  return 0;
}

static int ram_create(ino_t parent_ino, const char *name, umode_t mode,
                      struct vtfs_node_meta *out_meta) {
  struct vtfs_node *parent_node, *node;
  struct vtfs_entry *entry;

  if (strlen(name) > MAX_NAME_LEN)
    return -ENAMETOOLONG;

  mutex_lock(&vtfs_lock);
  parent_node = ram_find_node(parent_ino);
  if (!parent_node || !S_ISDIR(parent_node->mode)) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  if (ram_find_entry(parent_ino, name) != NULL) {
    mutex_unlock(&vtfs_lock);
    return -EEXIST;
  }

  node = kzalloc(sizeof(*node), GFP_KERNEL);
  entry = kzalloc(sizeof(*entry), GFP_KERNEL);
  if (!node || !entry) {
    kfree(node);
    kfree(entry);
    mutex_unlock(&vtfs_lock);
    return -ENOMEM;
  }

  node->ino = next_ino++;
  node->mode = mode;
  node->nlink = S_ISDIR(mode) ? 2 : 1;
  node->size = 0;
  node->data = NULL;
  list_add_tail(&node->list, &vtfs_nodes);

  entry->parent_ino = parent_ino;
  strscpy(entry->name, name, sizeof(entry->name));
  entry->node = node;
  list_add_tail(&entry->list, &vtfs_entries);

  if (S_ISDIR(mode))
    parent_node->nlink++;

  out_meta->ino = node->ino;
  out_meta->mode = node->mode;
  out_meta->nlink = node->nlink;
  out_meta->size = node->size;
  mutex_unlock(&vtfs_lock);
  return 0;
}

static int ram_unlink(ino_t parent_ino, const char *name) {
  struct vtfs_entry *entry;
  struct vtfs_node *node;

  mutex_lock(&vtfs_lock);
  entry = ram_find_entry(parent_ino, name);
  if (!entry) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  node = entry->node;
  if (S_ISDIR(node->mode)) {
    mutex_unlock(&vtfs_lock);
    return -EISDIR;
  }

  list_del(&entry->list);
  kfree(entry);

  if (node->nlink > 0)
    node->nlink--;
  if (node->nlink == 0) {
    list_del(&node->list);
    kfree(node->data);
    kfree(node);
  }
  mutex_unlock(&vtfs_lock);
  return 0;
}

static int ram_rmdir(ino_t parent_ino, const char *name) {
  struct vtfs_entry *entry;
  struct vtfs_node *node, *parent_node;

  mutex_lock(&vtfs_lock);
  entry = ram_find_entry(parent_ino, name);
  if (!entry) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  node = entry->node;
  if (!S_ISDIR(node->mode)) {
    mutex_unlock(&vtfs_lock);
    return -ENOTDIR;
  }
  if (ram_has_children(node->ino)) {
    mutex_unlock(&vtfs_lock);
    return -ENOTEMPTY;
  }

  parent_node = ram_find_node(parent_ino);
  if (parent_node && parent_node->nlink > 0)
    parent_node->nlink--;

  list_del(&entry->list);
  kfree(entry);
  list_del(&node->list);
  kfree(node);
  mutex_unlock(&vtfs_lock);
  return 0;
}

static int ram_link(ino_t target_ino, ino_t new_parent_ino, const char *new_name) {
  struct vtfs_node *target_node, *parent_node;
  struct vtfs_entry *entry;

  if (strlen(new_name) > MAX_NAME_LEN)
    return -ENAMETOOLONG;

  mutex_lock(&vtfs_lock);
  parent_node = ram_find_node(new_parent_ino);
  if (!parent_node || !S_ISDIR(parent_node->mode)) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  if (ram_find_entry(new_parent_ino, new_name) != NULL) {
    mutex_unlock(&vtfs_lock);
    return -EEXIST;
  }
  target_node = ram_find_node(target_ino);
  if (!target_node) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  if (S_ISDIR(target_node->mode)) {
    mutex_unlock(&vtfs_lock);
    return -EPERM;
  }

  entry = kzalloc(sizeof(*entry), GFP_KERNEL);
  if (!entry) {
    mutex_unlock(&vtfs_lock);
    return -ENOMEM;
  }
  entry->parent_ino = new_parent_ino;
  strscpy(entry->name, new_name, sizeof(entry->name));
  entry->node = target_node;
  list_add_tail(&entry->list, &vtfs_entries);

  target_node->nlink++;
  mutex_unlock(&vtfs_lock);
  return 0;
}

static int ram_truncate(ino_t ino, size_t new_size) {
  struct vtfs_node *node;
  char *new_buf;

  mutex_lock(&vtfs_lock);
  node = ram_find_node(ino);
  if (!node) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  if (S_ISDIR(node->mode)) {
    mutex_unlock(&vtfs_lock);
    return -EISDIR;
  }

  if (new_size == 0) {
    kfree(node->data);
    node->data = NULL;
    node->size = 0;
  } else if (new_size != node->size) {
    new_buf = krealloc(node->data, new_size, GFP_KERNEL);
    if (!new_buf) {
      mutex_unlock(&vtfs_lock);
      return -ENOMEM;
    }
    if (new_size > node->size)
      memset(new_buf + node->size, 0, new_size - node->size);
    node->data = new_buf;
    node->size = new_size;
  }
  mutex_unlock(&vtfs_lock);
  return 0;
}

static ssize_t ram_read(ino_t ino, loff_t offset, size_t len, char **out_kbuf) {
  struct vtfs_node *node;
  size_t avail, to_read;
  char *kbuf;

  if (offset < 0)
    return -EINVAL;
  if (len == 0)
    return 0;

  mutex_lock(&vtfs_lock);
  node = ram_find_node(ino);
  if (!node) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }
  if ((size_t)offset >= node->size) {
    mutex_unlock(&vtfs_lock);
    return 0;
  }

  avail = node->size - (size_t)offset;
  to_read = min3(len, avail, (size_t)MAX_RW_CHUNK);

  kbuf = kmalloc(to_read, GFP_KERNEL);
  if (!kbuf) {
    mutex_unlock(&vtfs_lock);
    return -ENOMEM;
  }
  memcpy(kbuf, node->data + offset, to_read);
  mutex_unlock(&vtfs_lock);

  *out_kbuf = kbuf;
  return (ssize_t)to_read;
}

static ssize_t ram_write(ino_t ino, loff_t *offset, const char *kbuf,
                         size_t len, bool append, size_t *out_new_size) {
  struct vtfs_node *node;
  size_t pos, end_pos;
  char *new_buf;

  if (*offset < 0)
    return -EINVAL;

  mutex_lock(&vtfs_lock);
  node = ram_find_node(ino);
  if (!node) {
    mutex_unlock(&vtfs_lock);
    return -ENOENT;
  }

  pos = append ? node->size : (size_t)*offset;
  end_pos = pos + len;

  if (end_pos > node->size) {
    new_buf = krealloc(node->data, end_pos, GFP_KERNEL);
    if (!new_buf) {
      mutex_unlock(&vtfs_lock);
      return -ENOMEM;
    }
    if (pos > node->size)
      memset(new_buf + node->size, 0, pos - node->size);
    node->data = new_buf;
    node->size = end_pos;
  }

  memcpy(node->data + pos, kbuf, len);
  *offset = (loff_t)end_pos;
  *out_new_size = node->size;
  mutex_unlock(&vtfs_lock);
  return (ssize_t)len;
}

/* =================== Слой VFS (Части 6–9) =================== */

static struct inode_operations vtfs_inode_ops;
static struct file_operations vtfs_dir_ops;
static struct file_operations vtfs_file_ops;

static struct inode *vtfs_iget(
    struct super_block *sb,
    const struct inode *dir,
    const struct vtfs_node_meta *meta
) {
  struct inode *inode = iget_locked(sb, meta->ino);
  if (!inode)
    return ERR_PTR(-ENOMEM);

  if (inode->i_state & I_NEW) {
    inode_init_owner(&nop_mnt_idmap, inode, dir, meta->mode);
    set_nlink(inode, meta->nlink);
    inode->i_size = meta->size;
    if (S_ISDIR(meta->mode)) {
      inode->i_op = &vtfs_inode_ops;
      inode->i_fop = &vtfs_dir_ops;
    } else {
      inode->i_op = &vtfs_inode_ops;
      inode->i_fop = &vtfs_file_ops;
    }
    unlock_new_inode(inode);
  } else {
    set_nlink(inode, meta->nlink);
    inode->i_size = meta->size;
  }
  return inode;
}

static struct dentry *vtfs_lookup(
    struct inode *parent_inode,
    struct dentry *child_dentry,
    unsigned int flag
) {
  struct vtfs_node_meta meta;
  struct inode *inode = NULL;
  int err;

  if (child_dentry->d_name.len > MAX_NAME_LEN)
    return ERR_PTR(-ENAMETOOLONG);

  err = ram_lookup(parent_inode->i_ino, child_dentry->d_name.name, &meta);
  if (err == 0) {
    inode = vtfs_iget(parent_inode->i_sb, parent_inode, &meta);
    if (IS_ERR(inode))
      return ERR_CAST(inode);
  }
  return d_splice_alias(inode, child_dentry);
}

static int vtfs_create(
    struct mnt_idmap *idmap,
    struct inode *parent_inode,
    struct dentry *child_dentry,
    umode_t mode,
    bool excl
) {
  struct vtfs_node_meta meta;
  struct inode *inode;
  int err;

  err = ram_create(parent_inode->i_ino, child_dentry->d_name.name,
                   S_IFREG | 0777, &meta);
  if (err)
    return err;

  inode = vtfs_iget(parent_inode->i_sb, parent_inode, &meta);
  if (IS_ERR(inode))
    return PTR_ERR(inode);

  d_instantiate(child_dentry, inode);
  return 0;
}

static int vtfs_unlink(struct inode *parent_inode, struct dentry *child_dentry) {
  int err = ram_unlink(parent_inode->i_ino, child_dentry->d_name.name);
  if (err)
    return err;

  return simple_unlink(parent_inode, child_dentry);
}

static int vtfs_mkdir(
    struct mnt_idmap *idmap,
    struct inode *parent_inode,
    struct dentry *child_dentry,
    umode_t mode
) {
  struct vtfs_node_meta meta;
  struct inode *inode;
  int err;

  err = ram_create(parent_inode->i_ino, child_dentry->d_name.name,
                   S_IFDIR | 0777, &meta);
  if (err)
    return err;

  inode = vtfs_iget(parent_inode->i_sb, parent_inode, &meta);
  if (IS_ERR(inode))
    return PTR_ERR(inode);

  inc_nlink(parent_inode);
  d_instantiate(child_dentry, inode);
  return 0;
}

static int vtfs_rmdir(struct inode *parent_inode, struct dentry *child_dentry) {
  int err = ram_rmdir(parent_inode->i_ino, child_dentry->d_name.name);
  if (err)
    return err;

  return simple_rmdir(parent_inode, child_dentry);
}

static int vtfs_link(
    struct dentry *old_dentry,
    struct inode *parent_dir,
    struct dentry *new_dentry
) {
  struct inode *inode = d_inode(old_dentry);
  int err;

  if (S_ISDIR(inode->i_mode))
    return -EPERM;

  err = ram_link(inode->i_ino, parent_dir->i_ino, new_dentry->d_name.name);
  if (err)
    return err;

  inc_nlink(inode);
  ihold(inode);
  d_instantiate(new_dentry, inode);
  return 0;
}

static int vtfs_setattr(
    struct mnt_idmap *idmap,
    struct dentry *dentry,
    struct iattr *attr
) {
  struct inode *inode = d_inode(dentry);
  int err;

  err = setattr_prepare(idmap, dentry, attr);
  if (err)
    return err;

  if (attr->ia_valid & ATTR_SIZE) {
    err = ram_truncate(inode->i_ino, (size_t)attr->ia_size);
    if (err)
      return err;
    truncate_setsize(inode, attr->ia_size);
  }

  setattr_copy(idmap, inode, attr);
  return 0;
}

static ssize_t vtfs_read(
    struct file *filp,
    char __user *buffer,
    size_t len,
    loff_t *offset
) {
  struct inode *inode = file_inode(filp);
  char *kbuf = NULL;
  ssize_t read_bytes;

  read_bytes = ram_read(inode->i_ino, *offset, len, &kbuf);
  if (read_bytes <= 0)
    return read_bytes;

  if (copy_to_user(buffer, kbuf, (size_t)read_bytes) != 0) {
    kfree(kbuf);
    return -EFAULT;
  }

  kfree(kbuf);
  *offset += read_bytes;
  return read_bytes;
}

static ssize_t vtfs_write(
    struct file *filp,
    const char __user *buffer,
    size_t len,
    loff_t *offset
) {
  struct inode *inode = file_inode(filp);
  char *kbuf;
  ssize_t written;
  size_t new_size = 0;

  if (len == 0)
    return 0;

  kbuf = kmalloc(len, GFP_KERNEL);
  if (!kbuf)
    return -ENOMEM;

  if (copy_from_user(kbuf, buffer, len) != 0) {
    kfree(kbuf);
    return -EFAULT;
  }

  written = ram_write(inode->i_ino, offset, kbuf, len,
                      (filp->f_flags & O_APPEND) != 0, &new_size);
  kfree(kbuf);
  if (written < 0)
    return written;

  i_size_write(inode, (loff_t)new_size);
  return written;
}

static int vtfs_iterate_shared(struct file *filp, struct dir_context *ctx) {
  struct inode *dir_inode = file_inode(filp);
  struct vtfs_entry *entry;
  loff_t pos = 2;

  if (!dir_emit_dots(filp, ctx))
    return 0;

  mutex_lock(&vtfs_lock);
  list_for_each_entry(entry, &vtfs_entries, list) {
    if (entry->parent_ino != dir_inode->i_ino)
      continue;

    if (pos >= ctx->pos) {
      unsigned char dtype = S_ISDIR(entry->node->mode) ? DT_DIR : DT_REG;
      if (!dir_emit(ctx, entry->name, strlen(entry->name),
                    entry->node->ino, dtype)) {
        mutex_unlock(&vtfs_lock);
        return 0;
      }
      ctx->pos++;
    }
    pos++;
  }
  mutex_unlock(&vtfs_lock);
  return 0;
}

static struct inode_operations vtfs_inode_ops = {
    .lookup = vtfs_lookup,
    .create = vtfs_create,
    .unlink = vtfs_unlink,
    .mkdir = vtfs_mkdir,
    .rmdir = vtfs_rmdir,
    .link = vtfs_link,
    .setattr = vtfs_setattr,
};

static struct file_operations vtfs_dir_ops = {
    .iterate_shared = vtfs_iterate_shared,
};

static struct file_operations vtfs_file_ops = {
    .read = vtfs_read,
    .write = vtfs_write,
};

static int vtfs_fill_super(struct super_block *sb, void *data, int silent) {
  struct vtfs_node_meta root_meta;
  struct inode *inode;
  int err;

  err = ram_init_root(&root_meta);
  if (err)
    return err;

  inode = vtfs_iget(sb, NULL, &root_meta);
  if (IS_ERR(inode)) {
    ram_clear();
    return PTR_ERR(inode);
  }

  sb->s_root = d_make_root(inode);
  if (sb->s_root == NULL) {
    ram_clear();
    return -ENOMEM;
  }

  LOG("Superblock filled, root ino=%d\n", ROOT_INO);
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
  ram_clear();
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
  ram_clear();
  LOG("VTFS left the kernel\n");
}

module_init(vtfs_init);
module_exit(vtfs_exit);