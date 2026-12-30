make all
sudo rmmod smarthome_drv spi_demo 2>/dev/null || true
for g in 396 255 397 298 427 428 429 430; do
    echo $g | sudo tee /sys/class/gpio/unexport 2>/dev/null || true
done
sudo insmod smarthome_drv/smarthome_drv.ko
ls -l /dev/smarthome