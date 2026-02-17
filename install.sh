# Installs all of the submodules
git submodule update --init --recursive

#installs required openEB dependencies
sudo apt update
sudo apt -y install apt-utils build-essential software-properties-common wget unzip curl git cmake
sudo apt -y install libopencv-dev libboost-all-dev libusb-1.0-0-dev libprotobuf-dev protobuf-compiler
sudo apt -y install libhdf5-dev hdf5-tools libglew-dev libglfw3-dev libcanberra-gtk-module ffmpeg

cd openEB
mkdir build
cd build
cmake .. -DPYBIND11_TEST=OFF -DCOMPILE_PYTHON3_BINDINGS=OFF
sudo cmake --build . --target install
export MV_HAL_PLUGIN_PATH=$MV_HAL_PLUGIN_PATH:/usr/local/hdf5/lib/plugin  # On Ubuntu 22.04
#Installs other required dependencies
sudo apt-get install -y g++ cmake gpsd libgps-dev ntpsec gpsd-clients

#Builds the project
cd ..
mkdir build
cd build 
cmake ..
cmake --build .
# sudo cp -r EBCSyncCapture /usr/local/bin/
cd ..

#Configures NTP sec
sudo cp ntp.conf /etc/ntpsec/ntp.conf
systemctl restart ntpsec.service

#Configures GPSD to work as a time server
sudo cp gpsd /etc/default/gpsd
systemctl restart gpsd.service
