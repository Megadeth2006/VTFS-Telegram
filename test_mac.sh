make
sudo insmod vtfs.ko
sudo mount -t vtfs -o uid=$(id -u),gid=$(id -g) "my_tg_fs" /mnt/vt
cd /mnt/vt

cat /sys/module/vtfs/parameters/mac_user_level   # 0 вывело
touch public.txt
echo "hello public" > public.txt
cat public.txt                                  
