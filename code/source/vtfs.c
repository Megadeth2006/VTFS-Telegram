#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/mnt_idmapping.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/cred.h>
#include <linux/kernel.h>
#include <linux/uidgid.h>
#include <linux/user_namespace.h>

#include "http.h"

#define MODULE_NAME "vtfs"
#define ROOT_INO 1000
#define MAX_NAME_LEN 255
#define WRITE_CHUNK 512
#define READ_CHUNK 4096

MODULE_LICENSE("GPL");
MODULE_AUTHOR("secs-dev");
MODULE_DESCRIPTION("VTFS kernel module with HTTP/Telegram backend");

#define LOG(fmt, ...) pr_info("[" MODULE_NAME "]: " fmt, ##__VA_ARGS__)

static char vtfs_token[256] = "vtfs";

struct vtfs_wire_meta {
  u64 ino;
  u32 mode;
  u32 nlink;
  u64 size;
  u32 uid;
  u32 gid;
} __attribute__((packed));

static int mac_user_level = 0;
module_param(mac_user_level, int, 0644);
MODULE_PARM_DESC(mac_user_level, "MAC clearance level (0=Public, 1=Secret)");


static int map_http_err(int64_t ret) {
  if (ret == 0)
    return 0;
  if (ret > 0)
    return -(int)ret;
  pr_err("[" MODULE_NAME "]: vtfs_http_call transport error: %lld\n", ret);
  return -EIO;
}

static char *alloc_encoded(const char *src) {
  size_t len = strlen(src);
  char *dst = kmalloc(len * 3 + 1, GFP_KERNEL);
  if (dst)
    encode(src, dst);
  return dst;
}

static int http_init_root(u32 uid, u32 gid, struct vtfs_wire_meta *meta) {
  char uid_s[32], gid_s[32];
  int64_t ret;
  snprintf(uid_s, sizeof(uid_s), "%u", uid);
  snprintf(gid_s, sizeof(gid_s), "%u", gid);
  ret = vtfs_http_call(vtfs_token, "init_root", (char *)meta,
                               sizeof(*meta), 2, "uid", uid_s, "gid", gid_s);
  return map_http_err(ret);
}

static int http_lookup(ino_t parent_ino, const char *name,
                       struct vtfs_wire_meta *meta) {
  char p_ino[32];
  char *enc_name = alloc_encoded(name);
  int64_t ret;

  if (!enc_name)
    return -ENOMEM;

  snprintf(p_ino, sizeof(p_ino), "%lu", parent_ino);
  ret = vtfs_http_call(vtfs_token, "lookup", (char *)meta, sizeof(*meta), 2,
                       "parent_ino", p_ino, "name", enc_name);
  kfree(enc_name);
  return map_http_err(ret);
}

static int http_create(ino_t parent_ino, const char *name, umode_t mode, u32 uid, u32 gid,
                       struct vtfs_wire_meta *meta) {
  char p_ino[32], mode_s[32], uid_s[32], gid_s[32];
  char *enc_name;
  int64_t ret;

  if (strlen(name) > MAX_NAME_LEN)
    return -ENAMETOOLONG;

  enc_name = alloc_encoded(name);
  if (!enc_name)
    return -ENOMEM;

  snprintf(p_ino, sizeof(p_ino), "%lu", parent_ino);
  snprintf(mode_s, sizeof(mode_s), "%u", mode);
  snprintf(uid_s, sizeof(uid_s), "%u", uid);
  snprintf(gid_s, sizeof(gid_s), "%u", gid);

  ret = vtfs_http_call(vtfs_token, "create", (char *)meta, sizeof(*meta), 5,
                       "parent_ino", p_ino, "name", enc_name, "mode", mode_s, "uid", uid_s, "gid", gid_s);
  kfree(enc_name);
  return map_http_err(ret);
}

static int http_unlink(ino_t parent_ino, const char *name) {
  char p_ino[32], dummy[16];
  char *enc_name = alloc_encoded(name);
  int64_t ret;

  if (!enc_name)
    return -ENOMEM;

  snprintf(p_ino, sizeof(p_ino), "%lu", parent_ino);
  ret = vtfs_http_call(vtfs_token, "unlink", dummy, sizeof(dummy), 2,
                       "parent_ino", p_ino, "name", enc_name);
  kfree(enc_name);
  return map_http_err(ret);
}

static int http_rmdir(ino_t parent_ino, const char *name) {
  char p_ino[32], dummy[16];
  char *enc_name = alloc_encoded(name);
  int64_t ret;

  if (!enc_name)
    return -ENOMEM;

  snprintf(p_ino, sizeof(p_ino), "%lu", parent_ino);
  ret = vtfs_http_call(vtfs_token, "rmdir", dummy, sizeof(dummy), 2,
                       "parent_ino", p_ino, "name", enc_name);
  kfree(enc_name);
  return map_http_err(ret);
}

static int http_link(ino_t target_ino, ino_t new_parent_ino, const char *name) {
  char t_ino[32], p_ino[32], dummy[16];
  char *enc_name;
  int64_t ret;

  if (strlen(name) > MAX_NAME_LEN)
    return -ENAMETOOLONG;

  enc_name = alloc_encoded(name);
  if (!enc_name)
    return -ENOMEM;

  snprintf(t_ino, sizeof(t_ino), "%lu", target_ino);
  snprintf(p_ino, sizeof(p_ino), "%lu", new_parent_ino);
  ret = vtfs_http_call(vtfs_token, "link", dummy, sizeof(dummy), 3,
                       "ino", t_ino, "parent_ino", p_ino, "name", enc_name);
  kfree(enc_name);
  return map_http_err(ret);
}

static int http_truncate(ino_t ino, size_t new_size) {
  char ino_s[32], sz_s[32], dummy[16];
  int64_t ret;

  snprintf(ino_s, sizeof(ino_s), "%lu", ino);
  snprintf(sz_s, sizeof(sz_s), "%zu", new_size);
  ret = vtfs_http_call(vtfs_token, "truncate", dummy, sizeof(dummy), 2,
                       "ino", ino_s, "size", sz_s);
  return map_http_err(ret);
}

static int http_setattr(ino_t ino, u32 mode, u32 uid, u32 gid) {
  char ino_s[32], mode_s[32], uid_s[32], gid_s[32], dummy[16];
  int64_t ret;

  snprintf(ino_s, sizeof(ino_s), "%lu", ino);
  snprintf(mode_s, sizeof(mode_s), "%u", mode);
  snprintf(uid_s, sizeof(uid_s), "%u", uid);
  snprintf(gid_s, sizeof(gid_s), "%u", gid);

  ret = vtfs_http_call(vtfs_token, "setattr", dummy, sizeof(dummy), 4,
                       "ino", ino_s, "mode", mode_s,
                       "uid", uid_s, "gid", gid_s);
  return map_http_err(ret);
}

static int http_write_chunk(ino_t ino, loff_t offset, bool append,
                            const char *data, size_t len, u64 *out_new_size) {
  char ino_s[32], off_s[32];
  char *hex_buf;
  size_t i;
  u64 resp_size = 0;
  int64_t ret;

  hex_buf = kmalloc(len * 2 + 1, GFP_KERNEL);
  if (!hex_buf)
    return -ENOMEM;

  for (i = 0; i < len; i++)
    sprintf(hex_buf + i * 2, "%02x", (unsigned char)data[i]);
  hex_buf[len * 2] = '\0';

  snprintf(ino_s, sizeof(ino_s), "%lu", ino);
  snprintf(off_s, sizeof(off_s), "%lld", offset);

  ret = vtfs_http_call(vtfs_token, "write", (char *)&resp_size, sizeof(resp_size), 4,
                       "ino", ino_s, "offset", off_s,
                       "append", append ? "1" : "0", "data", hex_buf);
  kfree(hex_buf);

  if (ret == 0)
    *out_new_size = resp_size;
  return map_http_err(ret);
}

/*  vfs */

static struct inode_operations vtfs_inode_ops;
static struct file_operations vtfs_dir_ops;
static struct file_operations vtfs_file_ops;

static struct inode *vtfs_iget(
    struct super_block *sb,
    const struct inode *dir,
    const struct vtfs_wire_meta *meta
) {
  struct inode *inode = iget_locked(sb, (unsigned long)meta->ino);
  if (!inode)
    return ERR_PTR(-ENOMEM);

  if (inode->i_state & I_NEW) {
    inode_init_owner(&nop_mnt_idmap, inode, dir, (umode_t)meta->mode);
    inode->i_uid = make_kuid(&init_user_ns, meta->uid);
    inode->i_gid = make_kgid(&init_user_ns, meta->gid);

    set_nlink(inode, meta->nlink);

    inode->i_size = (loff_t)meta->size;

    if (S_ISDIR(meta->mode)) {
      inode->i_op = &vtfs_inode_ops;
      inode->i_fop = &vtfs_dir_ops;
    } else {
      inode->i_op = &vtfs_inode_ops;
      inode->i_fop = &vtfs_file_ops;
    }
    unlock_new_inode(inode);
  } else {
    inode->i_mode = (umode_t)meta->mode;
    inode->i_uid = make_kuid(&init_user_ns, meta->uid);
    inode->i_gid = make_kgid(&init_user_ns, meta->gid);
    set_nlink(inode, meta->nlink);
    inode->i_size = (loff_t)meta->size;
    
  }
  return inode;
}

static struct dentry *vtfs_lookup(
    struct inode *parent_inode,
    struct dentry *child_dentry,
    unsigned int flag
) {
  struct vtfs_wire_meta meta;
  struct inode *inode = NULL;
  int err;

  if (child_dentry->d_name.len > MAX_NAME_LEN)
    return ERR_PTR(-ENAMETOOLONG);

  err = http_lookup(parent_inode->i_ino, child_dentry->d_name.name, &meta);
  if (err == 0) {
    inode = vtfs_iget(parent_inode->i_sb, parent_inode, &meta);
    if (IS_ERR(inode))
      return ERR_CAST(inode);
  } else if (err != -ENOENT) {
    return ERR_PTR(err);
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
  struct vtfs_wire_meta meta;
  struct inode *inode;
  int err;
  u32 uid = from_kuid(&init_user_ns, current_fsuid());
  u32 gid = from_kgid(&init_user_ns, current_fsgid());
  err = http_create(parent_inode->i_ino, child_dentry->d_name.name,
                    S_IFREG | (mode & 0777), uid, gid, &meta);
  if (err)
    return err;

  inode = vtfs_iget(parent_inode->i_sb, parent_inode, &meta);
  if (IS_ERR(inode))
    return PTR_ERR(inode);

  inode->i_private = (void *)(uintptr_t)mac_user_level; 

  d_instantiate(child_dentry, inode);
  return 0;
}

static int vtfs_unlink(struct inode *parent_inode, struct dentry *child_dentry) {
  int err = http_unlink(parent_inode->i_ino, child_dentry->d_name.name);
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
  struct vtfs_wire_meta meta;
  struct inode *inode;
  int err;
  u32 uid = from_kuid(&init_user_ns, current_fsuid());
  u32 gid = from_kgid(&init_user_ns, current_fsgid());
  err = http_create(parent_inode->i_ino, child_dentry->d_name.name,
                    S_IFDIR | (mode & 0777), uid, gid, &meta);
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
  int err = http_rmdir(parent_inode->i_ino, child_dentry->d_name.name);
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

  err = http_link(inode->i_ino, parent_dir->i_ino, new_dentry->d_name.name);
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
    err = http_truncate(inode->i_ino, (size_t)attr->ia_size);
    if (err)
      return err;
    truncate_setsize(inode, attr->ia_size);
  }
  if (attr->ia_valid & (ATTR_MODE | ATTR_UID | ATTR_GID)) {
    u32 new_mode = (attr->ia_valid & ATTR_MODE) ? attr->ia_mode : inode->i_mode;
    u32 new_uid = (attr->ia_valid & ATTR_UID)
                      ? from_kuid(&init_user_ns, attr->ia_uid)
                      : from_kuid(&init_user_ns, inode->i_uid);
    u32 new_gid = (attr->ia_valid & ATTR_GID)
                      ? from_kgid(&init_user_ns, attr->ia_gid)
                      : from_kgid(&init_user_ns, inode->i_gid);
    err = http_setattr(inode->i_ino, new_mode, new_uid, new_gid);
    if (err)
      return err;
  }

  setattr_copy(idmap, inode, attr);
  return 0;
}

static int vtfs_permission(
    struct mnt_idmap *idmap,
    struct inode *inode,
    int mask
) {
  int err;

  // дискреционная модель - проверка chmod/chown
  err = generic_permission(idmap, inode, mask);
  if (err)
    return err;

  // мандатная модель (MAC - модель Белла - Лападулы для файлов)
  if (S_ISREG(inode->i_mode)) {
    int file_level = (int)(uintptr_t)inode->i_private;

    // no read up: нельзя читать файл выше своего допуска
    if ((mask & MAY_READ) && mac_user_level < file_level)
      return -EACCES;

    // no write down: нельзя писать в файл ниже своего допуска (защита от утечки)
    if ((mask & (MAY_WRITE | MAY_APPEND)) && mac_user_level > file_level)
      return -EACCES;
  }

  return 0;
}

static ssize_t vtfs_read(
    struct file *filp,
    char __user *buffer,
    size_t len,
    loff_t *offset
) {
  struct inode *inode = file_inode(filp);
  size_t to_req;
  char *resp;
  u64 nbytes = 0;
  char ino_s[32], off_s[32], len_s[32];
  int err;

  if (len == 0)
    return 0;
  if (*offset < 0)
    return -EINVAL;

  to_req = min(len, (size_t)READ_CHUNK);
  resp = kmalloc(sizeof(u64) + to_req, GFP_KERNEL);
  if (!resp)
    return -ENOMEM;

  snprintf(ino_s, sizeof(ino_s), "%lu", inode->i_ino);
  snprintf(off_s, sizeof(off_s), "%lld", *offset);
  snprintf(len_s, sizeof(len_s), "%zu", to_req);

  err = map_http_err(vtfs_http_call(vtfs_token, "read", resp,
                                    sizeof(u64) + to_req, 3,
                                    "ino", ino_s, "offset", off_s,
                                    "len", len_s));
  if (err) {
    kfree(resp);
    return err;
  }

  memcpy(&nbytes, resp, sizeof(u64));
  if (nbytes > to_req) {
    kfree(resp);
    return -EIO;
  }
  if (nbytes == 0) {
    kfree(resp);
    return 0;
  }

  if (copy_to_user(buffer, resp + sizeof(u64), (size_t)nbytes) != 0) {
    kfree(resp);
    return -EFAULT;
  }

  kfree(resp);
  *offset += (loff_t)nbytes;
  return (ssize_t)nbytes;
}

static ssize_t vtfs_write(
    struct file *filp,
    const char __user *buffer,
    size_t len,
    loff_t *offset
) {
  struct inode *inode = file_inode(filp);
  char *kbuf;
  size_t done = 0;
  bool append = (filp->f_flags & O_APPEND) != 0;

  if (len == 0)
    return 0;
  if (*offset < 0)
    return -EINVAL;

  kbuf = kmalloc(len, GFP_KERNEL);
  if (!kbuf)
    return -ENOMEM;

  if (copy_from_user(kbuf, buffer, len) != 0) {
    kfree(kbuf);
    return -EFAULT;
  }

  while (done < len) {
    size_t chunk = min((size_t)(len - done), (size_t)WRITE_CHUNK);
    loff_t cur_off = append ? 0 : (*offset + (loff_t)done);
    u64 new_size = 0;
    int err = http_write_chunk(inode->i_ino, cur_off, append,
                               kbuf + done, chunk, &new_size);
    if (err) {
      kfree(kbuf);
      return done > 0 ? (ssize_t)done : err;
    }
    i_size_write(inode, (loff_t)new_size);
    if (append)
      *offset = (loff_t)new_size;
    done += chunk;
  }

  if (!append)
    *offset += (loff_t)done;

  kfree(kbuf);
  return (ssize_t)done;
}

static int vtfs_iterate_shared(struct file *filp, struct dir_context *ctx) {
  struct inode *dir_inode = file_inode(filp);
  const size_t resp_sz = 4096;
  char *resp;
  char ino_s[32], start_s[32];
  u32 count = 0, i;
  size_t pos_buf = sizeof(u32);
  int err;

  if (!dir_emit_dots(filp, ctx))
    return 0;

  resp = kmalloc(resp_sz, GFP_KERNEL);
  if (!resp)
    return -ENOMEM;

  snprintf(ino_s, sizeof(ino_s), "%lu", dir_inode->i_ino);
  snprintf(start_s, sizeof(start_s), "%lld", ctx->pos - 2);

  err = map_http_err(vtfs_http_call(vtfs_token, "list", resp, resp_sz, 2,
                                    "parent_ino", ino_s, "start", start_s));
  if (err) {
    kfree(resp);
    return err;
  }

  memcpy(&count, resp, sizeof(u32));
  for (i = 0; i < count; i++) {
    u64 child_ino;
    u8 dtype, nlen;
    char name_buf[MAX_NAME_LEN + 1];

    if (pos_buf + sizeof(u64) + 2 > resp_sz)
      break;
    memcpy(&child_ino, resp + pos_buf, sizeof(u64));
    pos_buf += sizeof(u64);
    dtype = (u8)resp[pos_buf++];
    nlen = (u8)resp[pos_buf++];

    if (nlen > MAX_NAME_LEN || pos_buf + nlen > resp_sz)
      break;
    memcpy(name_buf, resp + pos_buf, nlen);
    name_buf[nlen] = '\0';
    pos_buf += nlen;

    if (!dir_emit(ctx, name_buf, nlen, (ino_t)child_ino, dtype))
      break;
    ctx->pos++;
  }

  kfree(resp);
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
    .permission = vtfs_permission,
};

static struct file_operations vtfs_dir_ops = {
    .iterate_shared = vtfs_iterate_shared,
};

static struct file_operations vtfs_file_ops = {
    .read = vtfs_read,
    .write = vtfs_write,
};

static int vtfs_fill_super(struct super_block *sb, void *data, int silent) {
  struct vtfs_wire_meta root_meta;
  struct inode *inode;
  int err;
  u32 root_uid = 0, root_gid = 0;
  if (data) {
    char opts[128];
    char *opt, *p;
    strscpy(opts, (const char *)data, sizeof(opts));
    p = opts;
    while ((opt = strsep(&p, ",")) != NULL) {
      if (strncmp(opt, "uid=", 4) == 0) {
        if (kstrtou32(opt + 4, 10, &root_uid) != 0)
          return -EINVAL;
      } else if (strncmp(opt, "gid=", 4) == 0) {
        if (kstrtou32(opt + 4, 10, &root_gid) != 0)
          return -EINVAL;
      }
    }
  }
  err = http_init_root(root_uid, root_gid, &root_meta);
  if (err)
    return err;

  inode = vtfs_iget(sb, NULL, &root_meta);
  if (IS_ERR(inode))
    return PTR_ERR(inode);

  sb->s_root = d_make_root(inode);
  if (sb->s_root == NULL)
    return -ENOMEM;

  LOG("Superblock filled via HTTP backend, root ino=%llu\n", root_meta.ino);
  return 0;
}

static struct dentry *vtfs_mount(
    struct file_system_type *fs_type,
    int flags,
    const char *token,
    void *data
) {
  struct dentry *ret;

  if (token && token[0] != '\0' && strlen(token) <= 80) {
    encode(token, vtfs_token);
  } else {
    strscpy(vtfs_token, "vtfs", sizeof(vtfs_token));
  }

  ret = mount_nodev(fs_type, flags, data, vtfs_fill_super);
  if (IS_ERR(ret)) {
    pr_err("[" MODULE_NAME "]: Can't mount file system (check if Python server is running!)\n");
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
  LOG("VTFS (HTTP/Telegram) joined the kernel\n");
  return 0;
}

static void __exit vtfs_exit(void) {
  unregister_filesystem(&vtfs_fs_type);
  LOG("VTFS left the kernel\n");
}

module_init(vtfs_init);
module_exit(vtfs_exit);