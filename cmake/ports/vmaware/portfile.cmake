# header-only library
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO kernelwernel/VMAware
    REF a3cc54f7da798819d305fd1415daf1b8cd140c70
    SHA512 5498dde998f81a6113d24f9e7616960bf1f616290d799ad4063e021278d3b5b6e942368195021fff5193a85c6e34ed14c37fd2af95bce8ec17a7aee6f0acf31b
    HEAD_REF main
)

# Install codes
set(VMAWARE_SOURCE ${SOURCE_PATH}/src/vmaware.hpp)
file(INSTALL ${VMAWARE_SOURCE} DESTINATION ${CURRENT_PACKAGES_DIR}/include)

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
