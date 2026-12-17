sudo mount -t vtfs -o uid=$(id -u),gid=$(id -g) "my_tg_fs" /mnt/vt
cd /mnt/vt
touch my_file.txt
echo "hello" > my_file.txt
chmod 444 my_file.txt
echo "fail" > my_file.txt 