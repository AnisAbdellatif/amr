# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2023-present Advanced Micro Devices, Inc. All rights reserved.

cmake_minimum_required(VERSION 3.5.0)

project(ami-api)

include(CTest)
enable_testing()

option(UNIT_TESTING "" OFF)
option(WITH_EXAMPLES "" OFF)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka ${CMAKE_BINARY_DIR}/cmocka)

# test_ami_device.c test setup

add_executable(test_ami_device
	test_ami_device.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_device.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_pci.c
)

target_include_directories(test_ami_device PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../test
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami_device
	cmocka
	-Wl,--wrap=ioctl
	-Wl,--wrap=open
	-Wl,--wrap=close
	-Wl,--wrap=read
	-Wl,--wrap=write
	-Wl,--wrap=fopen
	-Wl,--wrap=fclose
	-Wl,--wrap=calloc
	-Wl,--wrap=getline
	-Wl,--wrap=ami_set_last_error
	-Wl,--wrap=ami_parse_bdf
	-Wl,--wrap=ami_sensor_discover
	-Wl,--wrap=ami_get_driver_version
	-Wl,--wrap=ami_mem_bar_write
)

# See https://gcc.gnu.org/onlinedocs/gcc/Other-Builtins.html
target_compile_options(test_ami_device PRIVATE
	-fno-builtin-calloc
)

add_test(NAME test_ami_device
	COMMAND test_ami_device
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_ami_reset.c test setup

add_executable(test_ami_reset
	test_ami_reset.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_device.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_mem_access.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_pci.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_program.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/md5.c
)

target_include_directories(test_ami_reset PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami_reset
	cmocka
	-Wl,--wrap=ioctl
	-Wl,--wrap=open
	-Wl,--wrap=close
	-Wl,--wrap=fopen
	-Wl,--wrap=opendir
	-Wl,--wrap=mkdir
	-Wl,--wrap=readdir
	-Wl,--wrap=access
	-Wl,--wrap=readlink
	-Wl,--wrap=write
	-Wl,--wrap=ami_msleep
	-Wl,--wrap=ami_sensor_discover
	-Wl,--wrap=ami_get_driver_version
)

add_test(NAME test_ami_reset
	COMMAND test_ami_reset
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_vfio_gcq

add_executable(test_vfio_gcq
	test_vfio_gcq.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_gcq_common.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_mfg_info.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_sdr.c
)

target_compile_definitions(test_vfio_gcq PRIVATE AMI_USERSPACE_DRIVER_ONLY)

target_include_directories(test_vfio_gcq PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/include
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_vfio_gcq
	cmocka
	pthread
	-Wl,--wrap=usleep
)

add_test(NAME test_vfio_gcq
	COMMAND test_vfio_gcq
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_vfio_open

add_executable(test_vfio_open
	test_vfio_open.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_gcq_common.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_sdr.c
)

target_compile_definitions(test_vfio_open PRIVATE AMI_USERSPACE_DRIVER_ONLY)

target_include_directories(test_vfio_open PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/include
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_vfio_open
	cmocka
	pthread
	-Wl,--wrap=open
	-Wl,--wrap=fopen
	-Wl,--wrap=mmap
	-Wl,--wrap=munmap
	-Wl,--wrap=usleep
)

add_test(NAME test_vfio_open
	COMMAND test_vfio_open
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_vfio_sensor

add_executable(test_vfio_sensor
	test_vfio_sensor.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_sdr.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_sensor.c
)

target_compile_definitions(test_vfio_sensor PRIVATE AMI_USERSPACE_DRIVER_ONLY)

target_include_directories(test_vfio_sensor PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/include
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_vfio_sensor
	cmocka
	-Wl,--wrap=calloc
	-Wl,--wrap=free
	-Wl,--wrap=clock_gettime
)

add_test(NAME test_vfio_sensor
	COMMAND test_vfio_sensor
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_vfio_reset

add_executable(test_vfio_reset
	test_vfio_reset.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_pci.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/md5.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_device.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_eeprom_access.c
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src/ami_program.c
)

target_compile_definitions(test_vfio_reset PRIVATE AMI_USERSPACE_DRIVER_ONLY)

target_include_directories(test_vfio_reset PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/include
	${CMAKE_CURRENT_SOURCE_DIR}/../vfio-driver/src
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_vfio_reset
	cmocka
	-Wl,--wrap=open
	-Wl,--wrap=opendir
	-Wl,--wrap=mkdir
	-Wl,--wrap=access
	-Wl,--wrap=readlink
	-Wl,--wrap=write
	-Wl,--wrap=ami_msleep
)

add_test(NAME test_vfio_reset
	COMMAND test_vfio_reset
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_ami_mem_access.c test setup

add_executable(test_ami_mem_access
	test_ami_mem_access.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_mem_access.c
)

target_include_directories(test_ami_mem_access PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../test
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami_mem_access
	cmocka
	-Wl,--wrap=ami_set_last_error
	-Wl,--wrap=ami_open_cdev
	-Wl,--wrap=ioctl
)

add_test(NAME test_ami_mem_access
	COMMAND test_ami_mem_access
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_ami_program.c test setup

add_executable(test_ami_program
	test_ami_program.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_program.c
)

target_include_directories(test_ami_program PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../test
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami_program
	cmocka
	-Wl,--wrap=ami_set_last_error
	-Wl,--wrap=ami_open_cdev
	-Wl,--wrap=ami_dev_pci_reload
	-Wl,--wrap=ami_dev_hot_reset
	-Wl,--wrap=ioctl
	-Wl,--wrap=fopen
	-Wl,--wrap=fseek
	-Wl,--wrap=ftell
	-Wl,--wrap=malloc
	-Wl,--wrap=fread
	-Wl,--wrap=ferror
	-Wl,--wrap=fclose
)

target_compile_options(test_ami_program PRIVATE
	-fno-builtin-malloc
)

add_test(NAME test_ami_program
	COMMAND test_ami_program
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_ami_sensor.c test setup

add_executable(test_ami_sensor
	test_ami_sensor.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami_sensor.c
)

target_include_directories(test_ami_sensor PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../test
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami_sensor
	cmocka
	-Wl,--wrap=ioctl
	-Wl,--wrap=ami_open_cdev
	-Wl,--wrap=ami_set_last_error
	-Wl,--wrap=ami_convert_num
	-Wl,--wrap=glob
	-Wl,--wrap=globfree
	-Wl,--wrap=stat
	-Wl,--wrap=open
	-Wl,--wrap=close
	-Wl,--wrap=read
	-Wl,--wrap=write
	-Wl,--wrap=calloc
	-Wl,--wrap=snprintf
)

target_compile_options(test_ami_sensor PRIVATE
	-fno-builtin-calloc
	-fno-builtin-snprintf
)

add_test(NAME test_ami_sensor
	COMMAND test_ami_sensor
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_ami.c test setup

add_executable(test_ami
	test_ami.c
	${CMAKE_CURRENT_SOURCE_DIR}/../src/ami.c
)

target_include_directories(test_ami PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../include
	${CMAKE_CURRENT_SOURCE_DIR}/../src
	${CMAKE_CURRENT_SOURCE_DIR}/../../test
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami
	cmocka
	-Wl,--wrap=open
	-Wl,--wrap=read
	-Wl,--wrap=close
)

add_test(NAME test_ami
	COMMAND test_ami
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# test_ami_base.c test setup

add_executable(test_ami_base
	test_ami_base.c
	${CMAKE_CURRENT_SOURCE_DIR}/../../driver/ami_base.c
)

target_include_directories(test_ami_base PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/../../driver
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami_base
	cmocka
)

add_test(NAME test_ami_base
	COMMAND test_ami_base
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

# unit test coverage setup

# test_ami_driver.c test setup

foreach(header cdev delay device eventfd fs idr kdev_t kernel list mutex pci pid printk
		rwsem semaphore types uaccess version)
	file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/kernel/linux/${header}.h "#include \"kernel_stub.h\"\n")
endforeach()

add_executable(test_ami_driver
	test_ami_driver.c
	${CMAKE_CURRENT_SOURCE_DIR}/../../driver/ami_base.c
	${CMAKE_CURRENT_SOURCE_DIR}/../../driver/ami_program.c
	${CMAKE_CURRENT_SOURCE_DIR}/../../driver/ami_vsec.c
)

target_include_directories(test_ami_driver PRIVATE
	${CMAKE_CURRENT_BINARY_DIR}/kernel
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../../driver
	${CMAKE_CURRENT_SOURCE_DIR}/../../ext/CMocka/include
)

target_link_libraries(test_ami_driver
	cmocka
)

add_test(NAME test_ami_driver
	COMMAND test_ami_driver
	WORKING_DIRECTORY ${UNIT_TEST_BIN_OUTPUT_DIR}
)

if (COVERAGE_ENABLE)
	include(${CMAKE_CURRENT_SOURCE_DIR}/../../test/CodeCoverage.cmake)
	append_coverage_compiler_flags()

	set(COVERAGE_EXCLUDES
		test_ami_device.c
		test_ami_reset.c
		test_vfio_gcq.c
		test_vfio_open.c
		test_vfio_reset.c
		test_vfio_sensor.c
		test_ami_mem_access.c
		test_ami_program.c
		test_ami_sensor.c
		test_ami.c
		test_ami_base.c
		test_ami_driver.c
	)

	SETUP_TARGET_FOR_COVERAGE_LCOV(
		NAME test_coverage
		EXECUTABLE ctest
		DEPENDENCIES
			test_ami_device
			test_ami_reset
			test_vfio_gcq
			test_vfio_open
			test_vfio_reset
			test_vfio_sensor
			test_ami_mem_access
			test_ami_program
			test_ami_sensor
			test_ami
			test_ami_base
			test_ami_driver
	)
endif()
