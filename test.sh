#!/bin/bash
set -e

echo "--- load module ---"
sudo insmod vtfs.ko
lsmod | grep vtfs

echo "--- mount ---"
sudo mkdir -p /mnt/vt
sudo mount -t vtfs "my_tg_fs" /mnt/vt
cd /mnt/vt

sudo rm -rf test.txt new_file.txt dir1 file1 file3 ascii.bin

echo "--- files ---"
sudo touch test.txt new_file.txt
ls -la
sudo rm test.txt new_file.txt
ls -la

echo "--- dirs ---"
sudo mkdir -p dir1/sub
sudo touch dir1/sub/tmp.txt
ls -la dir1/sub
sudo rmdir dir1/sub || true
sudo rm dir1/sub/tmp.txt
sudo rmdir dir1/sub dir1

echo "--- read / write ---"
sudo bash -c 'echo "hello world" > file1'
cat file1
sudo bash -c 'echo "test" > file1'
sudo bash -c 'echo "line 2" >> file1'
cat file1

sudo python3 -c 'open("ascii.bin", "wb").write(bytes(range(128)))'
python3 -c 'd = open("ascii.bin", "rb").read(); print("ascii:", len(d), d == bytes(range(128)))'

echo "--- hardlinks ---"
sudo ln file1 file3
ls -li file1 file3
sudo bash -c 'echo "updated" > file1'
sudo rm file1
cat file3

ls -la /mnt/vt

echo "--- cleanup ---"
cd ~
sudo umount /mnt/vt
sudo rmmod vtfs
sudo dmesg | tail -n 5