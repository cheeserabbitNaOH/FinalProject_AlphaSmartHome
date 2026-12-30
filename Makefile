CXX ?= g++
CXXFLAGS := -std=c++14 -O2 -Wall -Wextra

OPENCV_PKG := $(shell pkg-config --exists opencv4 && echo opencv4 || echo opencv)
OPENCV_CFLAGS := $(shell pkg-config --cflags $(OPENCV_PKG))
OPENCV_LIBS   := $(shell pkg-config --libs $(OPENCV_PKG))

GST_CFLAGS := $(shell pkg-config --cflags gstreamer-1.0 gstreamer-app-1.0)
GST_LIBS   := $(shell pkg-config --libs gstreamer-1.0 gstreamer-app-1.0)

CUDA_DIR ?= /usr/local/cuda
CUDA_CFLAGS := -I$(CUDA_DIR)/include
CUDA_LIBS   := -L$(CUDA_DIR)/lib64 -lcudart -lnvinfer

ALL_CFLAGS := $(CXXFLAGS) $(OPENCV_CFLAGS) $(GST_CFLAGS) $(CUDA_CFLAGS)
ALL_LIBS   := $(OPENCV_LIBS) $(GST_LIBS) $(CUDA_LIBS) -lpthread

.PHONY: all app module clean

all: app module

app: smarthome_core

smarthome_core: smarthome_core.cpp yolo_pose_trt.cpp yolo_pose_trt.hpp web_ui.hpp smarthome_drv/smarthome_ioctl.h
	$(CXX) $(ALL_CFLAGS) smarthome_core.cpp yolo_pose_trt.cpp -o $@ $(ALL_LIBS)

module:
	$(MAKE) -C smarthome_drv

clean:
	rm -f smarthome_core
	$(MAKE) -C smarthome_drv clean
