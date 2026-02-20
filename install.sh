# Installs all of the submodules
git submodule update --init --recursive

#installs required openEB dependencies
sudo apt update
sudo apt -y install apt-utils build-essential software-properties-common wget unzip curl git cmake
sudo apt -y install libopencv-dev libboost-all-dev libusb-1.0-0-dev libprotobuf-dev protobuf-compiler
sudo apt -y install libhdf5-dev hdf5-tools libglew-dev libglfw3-dev libcanberra-gtk-module ffmpeg
sudo apt -y install libgtest-dev libgmock-dev

cd openeb
mkdir build
cd build
cmake .. -DPYBIND11_TEST=OFF -DCOMPILE_PYTHON3_BINDINGS=OFF
cmake --build .
sudo cmake --build . --target install
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/local/lib
export HDF5_PLUGIN_PATH=$HDF5_PLUGIN_PATH:/usr/local/hdf5/lib/plugin  # On Ubuntu 22.04
export HDF5_PLUGIN_PATH=$HDF5_PLUGIN_PATH:/usr/local/lib/hdf5/plugin  # On Ubuntu 24.04

wget https://en.ids-imaging.com/files/downloads/ueye-evs/software/linux/462/ubuntu2204/ueye-evs_4.6.2.2_amd64.tar.gz
sudo mkdir -p /opt/ueye-evs
sudo tar xvf ./ueye-evs_4.6.2.2_amd64.tar.gz --directory=/opt/ueye-evs --strip-components=1
sudo /opt/ueye-evs/lib/ids/ueye_evs/scripts/setup.sh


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
