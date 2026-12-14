project(
    'code-mgmt',
    'cpp',
    version: '0.1',
    meson_version: '>=1.1.1',
    default_options: [
        'warning_level=3',
        'werror=true',
        'cpp_std=c++23',
        'b_lto=true',
    ],
)

systemd = dependency('systemd')
fmt = dependency('fmt')
servicedir = systemd.get_pkgconfig_variable('systemdsystemunitdir')
subdir('services')

cpp = meson.get_compiler('cpp')

test_compile_args = [
    '-fno-inline',
    '-fno-inline-functions',
    '-fno-jump-tables',
]
# Clang rejects these GCC-specific options.
if cpp.get_id() == 'gcc'
    test_compile_args += [
        '-fno-inline-small-functions',
        '-fno-default-inline',
        '-fno-tree-switch-conversion',
    ]
endif

# Keep branch IDs consistent when gcovr merges shared inline code from
# test and application targets. Other builds keep these flags test-only.
if get_option('b_coverage')
    add_project_arguments(test_compile_args, language: 'cpp')
    test_compile_args = []
endif

# clang with warning_level=3 and werror flags code that builds clean with gcc
if cpp.get_id() == 'clang'
    add_project_arguments(
        '-Wno-defaulted-function-deleted',
        '-Wno-unused-private-field',
        '-Wno-unused-const-variable',
        '-Wno-unused-variable',
        '-Wno-pessimizing-move',
        '-Wno-keyword-macro',
        '-Wno-unknown-pragmas',
        '-Wno-unused-but-set-variable',
        language: ['cpp'],
    )
endif

if cpp.has_header('CLI/CLI.hpp')
    CLI11_dep = declare_dependency()
else
    CLI11_dep = dependency('CLI11')
endif

if cpp.has_header('nlohmann/json.hpp')
    nlohmann_json = declare_dependency()
else
    nlohmann_json = dependency('nlohmann_json')
endif

phosphor_logging = dependency('phosphor-logging')

# Common configurations for src and test
cdata = configuration_data()

cdata.set_quoted('VERSION_IFACE', 'xyz.openbmc_project.Software.Version')
compiler_args = []
if get_option('MOCK_UTILS')
    compiler_args = ['-DMOCK_UTILS']
    if not get_option('b_coverage')
        compiler_args += ['-O3']
    endif
endif
cdata.set_quoted('IMG_UPLOAD_DIR_BASE', '/tmp/images/pldm/')
cdata.set(
    'FWSTATUS_POWER_STATE_SETTLE_DELAY_SEC',
    get_option('FWSTATUS_POWER_STATE_SETTLE_DELAY_SEC'),
)

if get_option('PSU_SUPPORT').enabled()
    add_project_arguments('-DPSU_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('PSU_SUPPORTED_MODEL', get_option('PSU_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'PSU_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Item.PowerSupply',
    )
    cdata.set_quoted('PSU_BUSNAME_UPDATER', 'com.Nvidia.Software.PSU.Updater')
    cdata.set_quoted('PSU_BUSNAME_INVENTORY', 'com.Nvidia.Powersupply')
    cdata.set_quoted('PSU_UPDATE_SERVICE', 'psu-update@.service')
endif

if get_option('FPGA_SUPPORT').enabled()
    add_project_arguments('-DFPGA_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('FPGA_SUPPORTED_MODEL', get_option('FPGA_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'FPGA_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Item.Chassis',
    )
    cdata.set_quoted('FPGA_BUSNAME_UPDATER', 'com.Nvidia.Software.FPGA.Updater')
    cdata.set_quoted('FPGA_BUSNAME_INVENTORY', 'com.Nvidia.Cec')
    cdata.set_quoted('FPGA_UPDATE_SERVICE', 'fpga-update@.service')
endif

if get_option('CPLD_SUPPORT').enabled()
    add_project_arguments('-DCPLD_SUPPORT', language: ['c', 'cpp'])
    cpld_model = get_option('CPLD_SUPPORTED_MODEL')
    if cpld_model != ''
        cdata.set_quoted('CPLD_SUPPORTED_MODEL', cpld_model)
    endif
    cdata.set_quoted(
        'CPLD_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Item.Chassis',
    )
    cdata.set_quoted('CPLD_BUSNAME_UPDATER', 'com.Nvidia.Software.CPLD.Updater.')
    cdata.set_quoted('CPLD_BUSNAME_INVENTORY', 'com.Nvidia.Cpld')
    cdata.set_quoted('CPLD_UPDATE_SERVICE', 'cpld-update@.service')
endif

if get_option('RT_SUPPORT').enabled()
    add_project_arguments('-DRT_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('RT_SUPPORTED_MODEL', get_option('RT_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'RT_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Item.PCIeDevice',
    )
    cdata.set_quoted('RT_BUSNAME_UPDATER', 'com.Nvidia.Software.RT.Updater')
    cdata.set_quoted('RT_BUSNAME_INVENTORY', get_option('RT_BUSNAME_INVENTORY'))
    cdata.set_quoted('RT_UPDATE_SERVICE', 'rt-update@.service')
    cdata.set_quoted('RT_UPDATE_SINGLE_SERVICE', 'rt-update-direct@.service')
    cdata.set_quoted(
        'RT_INVENTORY_PATH',
        '/xyz/openbmc_project/inventory/system/chassis/HGX_PCIeRetimer_',
    )
    cdata.set_quoted('RT_INVENTORY_FORMAT', 'HGX_PCIeRetimer_%u')
    cdata.set_quoted(
        'RT_SW_VERSION_PATH',
        '/xyz/openbmc_project/software/HGX_FW_PCIeRetimer_%u',
    )
    cdata.set_quoted('RT_SW_ID_FORMAT', 'HGX_FW_PCIeRetimer_%u')
    cdata.set_quoted('RT_NAME', 'HGX_FW_PCIeRetimer')
    cdata.set('SUPPORTED_RETIMERS', 8)
    cdata.set('RT_UPDATE_TIMEOUT', get_option('RT_UPDATE_TIMEOUT'))
endif

if get_option('IGX_FLASH_SUPPORT').enabled()
    add_project_arguments('-DIGX_FLASH_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('IGX_SUPPORTED_MODEL', get_option('IGX_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'IGX_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Item.Chassis',
    )
    cdata.set_quoted('IGX_BUSNAME_UPDATER', 'com.Nvidia.Software.IGX.Updater')
    cdata.set_quoted('IGX_BUSNAME_INVENTORY', 'com.Nvidia.IGX')
    cdata.set_quoted('IGX_UPDATE_SERVICE', 'igx-update@.service')
endif

if get_option('VHMC_FLASH_SUPPORT').enabled()
    add_project_arguments('-DVHMC_FLASH_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('VHMC_SUPPORTED_MODEL', get_option('VHMC_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'VHMC_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted('VHMC_BUSNAME_UPDATER', 'com.Nvidia.Software.vHMC.Updater')
    cdata.set_quoted('VHMC_BUSNAME_INVENTORY', 'com.Nvidia.VHMC')
    cdata.set_quoted('VHMC_UPDATE_SERVICE', 'vhmc-update@.service')
    cdata.set_quoted('VHMC_CONFIG_SCRIPT', get_option('VHMC_CONFIG_SCRIPT'))
    cdata.set_quoted(
        'VHMC_FIRMWARE_INVENTORY_ID',
        get_option('VHMC_FIRMWARE_INVENTORY_ID'),
    )
    cdata.set_quoted(
        'VHMC_FIRMWARE_MANUFACTURER',
        get_option('VHMC_FIRMWARE_MANUFACTURER'),
    )
    cdata.set_quoted(
        'VHMC_FIRMWARE_DESCRIPTION',
        get_option('VHMC_FIRMWARE_DESCRIPTION'),
    )
    cdata.set_quoted(
        'VHMC_FIRMWARE_INVENTORY_OBJPATH',
        '/xyz/openbmc_project/software',
    )
    cdata.set_quoted('VHMC_HASH_COMPUTE_OBJPATH', '/com/Nvidia/ComputeHash')
endif

if get_option('SMCU_FLASH_SUPPORT').enabled()
    add_project_arguments('-DSMCU_FLASH_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('SMCU_SUPPORTED_MODEL', get_option('SMCU_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'SMCU_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted('SMCU_BUSNAME_UPDATER', 'com.Nvidia.Software.SMCU.Updater')
    cdata.set_quoted('SMCU_BUSNAME_INVENTORY', 'com.Nvidia.SMCU')
    cdata.set_quoted('SMCU_UPDATE_SERVICE', 'smcu-update@.service')
endif

if get_option('SEP_FLASH_SUPPORT').enabled()
    add_project_arguments('-DSEP_FLASH_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('SEP_SUPPORTED_MODEL', get_option('SEP_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'SEP_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted('SEP_BUSNAME_UPDATER', 'com.Nvidia.Software.SEP.Updater')
    cdata.set_quoted('SEP_BUSNAME_INVENTORY', 'com.Nvidia.SEP')
    cdata.set_quoted('SEP_UPDATE_SERVICE', 'sep-update@.service')
    cdata.set('SEP_TIMEOUT', get_option('SEP_TIMEOUT'))
endif

if get_option('IGX_FUSE_SUPPORT').enabled()
    add_project_arguments('-DIGX_FUSE_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'IGX_FUSE_SUPPORTED_MODEL',
        get_option('IGX_FUSE_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'IGX_FUSE_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'IGX_FUSE_BUSNAME_UPDATER',
        'com.Nvidia.Software.IGXFUSE.Updater',
    )
    cdata.set_quoted('IGX_FUSE_BUSNAME_INVENTORY', 'com.Nvidia.IGXFUSE')
    cdata.set_quoted('IGX_FUSE_UPDATE_SERVICE', 'igx-fuse-update@.service')
endif

if get_option('PEX_SUPPORT').enabled()
    add_project_arguments('-DPEX_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted('PEX_SUPPORTED_MODEL', get_option('PEX_SUPPORTED_MODEL'))
    cdata.set_quoted(
        'PEX_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Item.Chassis',
    )
    cdata.set_quoted('PEX_BUSNAME_UPDATER', 'com.Nvidia.Software.PEX.Updater')
    cdata.set_quoted('PEX_BUSNAME_INVENTORY', 'com.Nvidia.Pex')
    cdata.set_quoted('PEX_UPDATE_SERVICE', 'pex-update@.service')
endif

if get_option('GPU_OCP_RECOVERY_SUPPORT').enabled()
    add_project_arguments('-DGPU_OCP_RECOVERY_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'GPU_OCP_RECOVERY_SUPPORTED_MODEL',
        get_option('GPU_OCP_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted('GPU_OCP_FSP_COMP_ID', '49153')
    cdata.set_quoted('GPU_OCP_BUILD_INFO_COMP_ID', '49155')
    cdata.set_quoted('GPU_OCP_OOBHUB_COMP_ID', '49154')
    cdata.set_quoted('GPU_OCP_FSP_RT_COMP_ID', '49156')
    cdata.set_quoted(
        'GPU_OCP_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'GPU_OCP_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.OCP.GPU.Recovery',
    )
    cdata.set_quoted('GPU_OCP_RECOVERY_NAME', 'HGX_FW_GPU_OCP_Recovery')
    cdata.set_quoted(
        'GPU_OCP_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted(
        'GPU_OCP_RECOVERY_INVENTORY_PATH',
        '/xyz/openbmc_project/PLDM',
    )
    cdata.set_quoted('GPU_OCP_RECOVERY_UPDATE_SERVICE', 'ocp-recovery@.service')
    if get_option('GPU_OCP_RECOVERY_COMPAT_CP2112').enabled()
        add_project_arguments(
            '-DGPU_OCP_RECOVERY_COMPAT_CP2112',
            language: ['c', 'cpp'],
        )
    endif
endif

if get_option('NVME_SUPPORT').enabled()
    add_project_arguments('-DNVME_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'NVME_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Item.Drive',
    )
    cdata.set_quoted('NVME_BUSNAME_UPDATER', 'com.Nvidia.Software.NVMe.Updater')
    cdata.set_quoted('NVME_BUSNAME_INVENTORY', 'xyz.openbmc_project.NVMeDevice')
    cdata.set_quoted('NVME_UPDATE_SERVICE', 'nvme-update@.service')
    cdata.set_quoted('NVME_UPDATE_REQUEST_DIR', '/run/nvidia-nvme-update')
    cdata.set_quoted(
        'NVME_INVENTORY_PATH',
        '/xyz/openbmc_project/inventory/system/nvme/',
    )
    cdata.set_quoted('NVME_NAME', 'NVMe_SSD')
    cdata.set('NVME_UPDATE_TIMEOUT', get_option('NVME_UPDATE_TIMEOUT'))
endif

cdata.set_quoted(
    'DEBUG_TOKEN_INSTALL_SUPPORTED_MODEL',
    get_option('DEBUG_TOKEN_INSTALL_SUPPORTED_MODEL'),
)
cdata.set_quoted(
    'DEBUG_TOKEN_ERASE_SUPPORTED_MODEL',
    get_option('DEBUG_TOKEN_ERASE_SUPPORTED_MODEL'),
)
cdata.set_quoted(
    'DEBUG_TOKEN_INVENTORY_IFACE',
    'xyz.openbmc_project.Inventory.Decorator.Asset',
)
cdata.set_quoted(
    'DEBUG_TOKEN_INSTALL_BUSNAME_UPDATER',
    'com.Nvidia.Software.DebugTokenInstall.Updater',
)
cdata.set_quoted(
    'DEBUG_TOKEN_ERASE_BUSNAME_UPDATER',
    'com.Nvidia.Software.DebugTokenErase.Updater',
)
cdata.set_quoted('DEBUG_TOKEN_INSTALL_NAME', 'Debug_Token_Install')
cdata.set_quoted('DEBUG_TOKEN_ERASE_NAME', 'Debug_Token_Erase')
cdata.set_quoted('DEBUG_TOKEN_BUSNAME_INVENTORY', 'xyz.openbmc_project.PLDM')
cdata.set_quoted('DEBUG_TOKEN_INVENTORY_PATH', '/xyz/openbmc_project/PLDM')
cdata.set_quoted('DEBUG_TOKEN_UPDATE_SERVICE', 'debug-token-update@.service')

if get_option('DEBUG_TOKEN_SUPPORT').enabled()
    add_project_arguments('-DDEBUG_TOKEN_SUPPORT', language: ['c', 'cpp'])
endif

if get_option('GLACIER_RECOVERY_SUPPORT').enabled()
    add_project_arguments('-DGLACIER_RECOVERY_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'GLACIER_RECOVERY_SUPPORTED_MODEL',
        get_option('GLACIER_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'GLACIER_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'GLACIER_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.GlacierRecovery.Updater',
    )
    cdata.set_quoted(
        'GLACIER_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted(
        'GLACIER_RECOVERY_UPDATE_SERVICE',
        'glacier-recovery@.service',
    )
    cdata.set_quoted('GLACIER_RECOVERY_NAME', 'GlacierCrisisRecovery')
    cdata.set('GLACIER_RECOVERY_TIMEOUT', get_option('GLACIER_RECOVERY_TIMEOUT'))
endif

if get_option('MTD_UPDATER_SUPPORT').enabled()
    add_project_arguments('-DMTD_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'MTD_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'MTD_BUSNAME_UPDATER_BASE',
        'com.Nvidia.Software.MTD.Updater.',
    )
    cdata.set_quoted('MTD_BUSNAME_INVENTORY_BASE', 'com.Nvidia.MTD.')
    cdata.set_quoted('MTD_UPDATE_SERVICE', 'mtd-update@.service')
    cdata.set('MTD_UPDATE_TIMEOUT', get_option('MTD_UPDATE_TIMEOUT'))
endif

if get_option('SWITCHTEC_FUSE_SUPPORT').enabled()
    add_project_arguments('-DSWITCHTEC_FUSE_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'SWITCHTEC_SUPPORTED_MODEL',
        get_option('SWITCHTEC_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'SWITCHTEC_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'SWITCHTEC_BUSNAME_UPDATER',
        'com.Nvidia.Software.Switchtec.Updater',
    )
    cdata.set_quoted('SWITCHTEC_BUSNAME_INVENTORY', 'com.Nvidia.Switchtec')
    cdata.set_quoted('SWITCHTEC_FUSE_SERVICE', 'switchtec-fuser@.service')
    cdata.set('SWITCHTEC_FUSE_TIMEOUT', get_option('SWITCHTEC_FUSE_TIMEOUT'))
endif

if get_option('JAMPLAYER_SUPPORT').enabled()
    add_project_arguments('-DJAMPLAYER_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'JAMPLAYER_SUPPORTED_MODEL',
        get_option('JAMPLAYER_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'JAMPLAYER_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'JAMPLAYER_BUSNAME_UPDATER',
        'com.Nvidia.Software.Jamplayer.Updater',
    )
    cdata.set_quoted('JAMPLAYER_BUSNAME_INVENTORY', 'com.Nvidia.Jamplayer')
    cdata.set_quoted('JAMPLAYER_SERVICE', 'jamplayer-flash@.service')
    cdata.set_quoted('JAMPLAYER_NAME', get_option('JAMPLAYER_NAME'))
    cdata.set('JAMPLAYER_TIMEOUT', get_option('JAMPLAYER_TIMEOUT'))
endif

if get_option('VMEPLAYER_SUPPORT').enabled()
    add_project_arguments('-DVMEPLAYER_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'VMEPLAYER_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'VMEPLAYER_BUSNAME_UPDATER',
        'com.Nvidia.Software.Vmeplayer.Updater.',
    )
    cdata.set_quoted('VMEPLAYER_BUSNAME_INVENTORY', 'com.Nvidia.Vmeplayer.')
    cdata.set_quoted('VMEPLAYER_SERVICE', 'vmeplayer-flash@.service')
    cdata.set('VMEPLAYER_TIMEOUT', get_option('VMEPLAYER_TIMEOUT'))
endif

if get_option('CONNECTX_RECOVERY_SUPPORT').enabled()
    add_project_arguments('-DCONNECTX_RECOVERY_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'CONNECTX_RECOVERY_SUPPORTED_MODEL',
        get_option('CONNECTX_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'CONNECTX_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'CONNECTX_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.ConnectXRecovery.Updater',
    )
    cdata.set_quoted(
        'CONNECTX_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted(
        'CONNECTX_RECOVERY_UPDATE_SERVICE',
        'connectx-recovery@.service',
    )
    cdata.set_quoted('CONNECTX_RECOVERY_NAME', 'ConnectXRecovery')
    cdata.set(
        'CONNECTX_RECOVERY_TIMEOUT',
        get_option('CONNECTX_RECOVERY_TIMEOUT'),
    )
endif

if get_option('NVSWITCH_RECOVERY_SUPPORT').enabled()
    add_project_arguments('-DNVSWITCH_RECOVERY_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'NVSWITCH_RECOVERY_SUPPORTED_MODEL',
        get_option('NVSWITCH_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'NVSWITCH_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'NVSWITCH_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.NVSwitchRecovery.Updater',
    )
    cdata.set_quoted(
        'NVSWITCH_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted(
        'NVSWITCH_RECOVERY_UPDATE_SERVICE',
        'nvswitch-recovery@.service',
    )
    cdata.set_quoted('NVSWITCH_RECOVERY_NAME', 'NVSwitchRecovery')
    cdata.set(
        'NVSWITCH_RECOVERY_TIMEOUT',
        get_option('NVSWITCH_RECOVERY_TIMEOUT'),
    )
endif

if get_option('NVLINKMANAGEMENTNIC_RECOVERY_SUPPORT').enabled()
    add_project_arguments(
        '-DNVLINKMANAGEMENTNIC_RECOVERY_SUPPORT',
        language: ['c', 'cpp'],
    )
    cdata.set_quoted(
        'NVLINKMANAGEMENTNIC_RECOVERY_SUPPORTED_MODEL',
        get_option('NVLINKMANAGEMENTNIC_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'NVLINKMANAGEMENTNIC_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'NVLINKMANAGEMENTNIC_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.NVLinkManagementNICRecovery.Updater',
    )
    cdata.set_quoted(
        'NVLINKMANAGEMENTNIC_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted(
        'NVLINKMANAGEMENTNIC_RECOVERY_UPDATE_SERVICE',
        'nvlinkmgmt-nic-recovery@.service',
    )
    cdata.set_quoted(
        'NVLINKMANAGEMENTNIC_RECOVERY_NAME',
        'NVLinkManagementNICRecovery',
    )
    cdata.set(
        'NVLINKMANAGEMENTNIC_RECOVERY_TIMEOUT',
        get_option('NVLINKMANAGEMENTNIC_RECOVERY_TIMEOUT'),
    )
endif

if get_option('AP_IMAGE_VERIFICATION').enabled()
    add_project_arguments('-DAP_IMAGE_VERIFICATION', language: ['c', 'cpp'])

    if get_option('VERIFY_PCIECHIP').enabled()
        add_project_arguments('-DVERIFY_PCIECHIP', language: ['c', 'cpp'])
        cdata.set_quoted('PUBKEY_PCIECHIP', get_option('PUBKEY_PCIECHIP'))
    endif

    if get_option('VERIFY_CPLD').enabled()
        add_project_arguments('-DVERIFY_CPLD', language: ['c', 'cpp'])
        cdata.set_quoted('PUBKEY_CPLD', get_option('PUBKEY_CPLD'))
    endif

    if get_option('VERIFY_JAMPLAYER').enabled()
        add_project_arguments('-DVERIFY_JAMPLAYER', language: ['c', 'cpp'])
        cdata.set_quoted('PUBKEY_JAMPLAYER', get_option('PUBKEY_JAMPLAYER'))
    endif
endif

if get_option('MCU_RECOVERY_SUPPORT').enabled()
    add_project_arguments('-DMCU_RECOVERY_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'MCU_RECOVERY_SUPPORTED_MODEL',
        get_option('MCU_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'MCU_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'MCU_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.MCURecovery.Updater.',
    )
    cdata.set_quoted(
        'MCU_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted('MCU_RECOVERY_NAME', 'MCURecovery')
    cdata.set_quoted('MCU_RECOVERY_UPDATE_SERVICE', 'mcu-recovery@.service')
    cdata.set('MCU_RECOVERY_TIMEOUT', get_option('MCU_RECOVERY_TIMEOUT'))
endif

if get_option('USB_RECOVERY_COMPAT_NO_UDEV').enabled()
    add_project_arguments(
        '-DUSB_RECOVERY_COMPAT_NO_UDEV',
        language: ['c', 'cpp'],
    )
endif

if get_option('SPI_PROGRAMMER_SUPPORT').enabled()
    add_project_arguments('-DSPI_PROGRAMMER_SUPPORT', language: ['c', 'cpp'])
    cdata.set_quoted(
        'SPI_PROGRAMMER_SUPPORTED_MODEL',
        get_option('SPI_PROGRAMMER_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'SPI_PROGRAMMER_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'SPI_PROGRAMMER_BUSNAME_UPDATER',
        'com.Nvidia.Software.SPIProgrammer.Updater',
    )
    cdata.set_quoted(
        'SPI_PROGRAMMER_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted('SPI_PROGRAMMER_NAME', 'SPIProgrammer')
    cdata.set_quoted('SPI_PROGRAMMER_UPDATE_SERVICE', 'spi-programmer@.service')
    cdata.set('SPI_PROGRAMMER_TIMEOUT', get_option('SPI_PROGRAMMER_TIMEOUT'))
endif

if get_option('USBRCM_RECOVERY_SUPPORT').enabled()
    add_project_arguments('-DUSBRCM_RECOVERY_SUPPORT', language: 'cpp')
    cdata.set_quoted(
        'USBRCM_RECOVERY_SUPPORTED_MODEL',
        get_option('USBRCM_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'USBRCM_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'USBRCM_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.USBRCMRecovery.Updater',
    )
    cdata.set_quoted(
        'USBRCM_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted('USBRCM_RECOVERY_NAME', 'USBRCMRecovery')
    cdata.set_quoted(
        'USBRCM_RECOVERY_UPDATE_SERVICE',
        'usb-rcm-recovery@.service',
    )
    cdata.set('USBRCM_RECOVERY_TIMEOUT', get_option('USBRCM_RECOVERY_TIMEOUT'))
endif

if get_option('USBDFU_RECOVERY_SUPPORT').enabled()
    # usbdfu-recovery-tool CLI and usb-dfu-recovery worker
    cdata.set_quoted('USBDFU_UTIL_PATH', get_option('USBDFU_UTIL_PATH'))
    cdata.set_quoted(
        'USBDFU_RECOVERY_DFU_ALT',
        get_option('USBDFU_RECOVERY_DFU_ALT'),
    )
    cdata.set(
        'USBDFU_RECOVERY_FLASH_LENGTH',
        get_option('USBDFU_RECOVERY_FLASH_LENGTH'),
    )
    cdata.set_quoted(
        'USBDFU_RECOVERY_CONFIG_PATH',
        get_option('USBDFU_RECOVERY_CONFIG_PATH'),
    )
    cdata.set(
        'USBDFU_RECOVERY_FLASH_TIMEOUT',
        get_option('USBDFU_RECOVERY_FLASH_TIMEOUT'),
    )

    # USBDFURecovery item-updater (code-manager -u USBDFURecovery)
    add_project_arguments('-DUSBDFU_RECOVERY_SUPPORT', language: 'cpp')
    cdata.set_quoted(
        'USBDFU_RECOVERY_SUPPORTED_MODEL',
        get_option('USBDFU_RECOVERY_SUPPORTED_MODEL'),
    )
    cdata.set_quoted(
        'USBDFU_RECOVERY_INVENTORY_IFACE',
        'xyz.openbmc_project.Inventory.Decorator.Asset',
    )
    cdata.set_quoted(
        'USBDFU_RECOVERY_BUSNAME_UPDATER',
        'com.Nvidia.Software.USBDFURecovery.Updater',
    )
    cdata.set_quoted(
        'USBDFU_RECOVERY_BUSNAME_INVENTORY',
        'xyz.openbmc_project.PLDM',
    )
    cdata.set_quoted('USBDFU_RECOVERY_NAME', 'USBDFURecovery')
    cdata.set_quoted(
        'USBDFU_RECOVERY_UPDATE_SERVICE',
        'usb-dfu-recovery@.service',
    )
    cdata.set('USBDFU_RECOVERY_TIMEOUT', get_option('USBDFU_RECOVERY_TIMEOUT'))
endif

cdata.set_quoted('SOFTWARE_OBJPATH', '/xyz/openbmc_project/software/other')
cdata.set_quoted('ACTIVATE_INTERFACE', 'xyz.openbmc_project.Software.Activation')


cdata.set_quoted('INVENTORY_PATH', '/xyz/openbmc_project/inventory/')

cdata.set_quoted('MAPPER_BUSNAME', 'xyz.openbmc_project.ObjectMapper')
cdata.set_quoted('MAPPER_INTERFACE', 'xyz.openbmc_project.ObjectMapper')
cdata.set_quoted('MAPPER_PATH', '/xyz/openbmc_project/object_mapper')

cdata.set_quoted('ITEM_IFACE', 'xyz.openbmc_project.Inventory.Item')
cdata.set_quoted('ASSET_IFACE', 'xyz.openbmc_project.Inventory.Decorator.Asset')
cdata.set_quoted('SKU_IFACE', 'xyz.openbmc_project.Inventory.Decorator.SKU')
cdata.set_quoted('VERSION_IFACE', 'xyz.openbmc_project.Software.Version')
cdata.set_quoted('ACTIVATION_FWD_ASSOCIATION', 'inventory')
cdata.set_quoted('ACTIVATION_REV_ASSOCIATION', 'activation')
cdata.set_quoted('ACTIVE_FWD_ASSOCIATION', 'active')
cdata.set_quoted('ACTIVE_REV_ASSOCIATION', 'software_version')
cdata.set_quoted('FUNCTIONAL_FWD_ASSOCIATION', 'functional')
cdata.set_quoted('FUNCTIONAL_REV_ASSOCIATION', 'software_version')
cdata.set_quoted('UPDATEABLE_FWD_ASSOCIATION', 'updateable')
cdata.set_quoted('UPDATEABLE_REV_ASSOCIATION', 'software_version')
cdata.set_quoted('VERSION', 'Version')
cdata.set_quoted('PRESENT', 'Present')
cdata.set_quoted('MANUFACTURER', 'Manufacturer')
cdata.set_quoted('MODEL', 'Model')
cdata.set_quoted('PART_NUMBER', 'PartNumber')



cdata.set_quoted('SYSTEMD_BUSNAME', 'org.freedesktop.systemd1')
cdata.set_quoted('SYSTEMD_PATH', '/org/freedesktop/systemd1')
cdata.set_quoted('SYSTEMD_INTERFACE', 'org.freedesktop.systemd1.Manager')
cdata.set_quoted('INVENTORY_PATH_BASE', get_option('INVENTORY_PATH_BASE'))
cdata.set('NON_PLDM_DEFAULT_TIMEOUT', get_option('NON_PLDM_DEFAULT_TIMEOUT'))

phosphor_dbus_interfaces = dependency('phosphor-dbus-interfaces')
phosphor_logging = dependency('phosphor-logging')
sdbusplus = dependency('sdbusplus')
ssl = dependency('openssl')
libpldm = dependency('libpldm')
libgpiocxx = dependency('libgpiodcxx', default_options: ['bindings=cxx'])

add_project_link_arguments(['-lstdc++fs'], language: 'cpp')

if get_option('NVSWITCH_CONFIG_SUPPORT').enabled()
    add_project_arguments('-DNVSWITCH_CONFIG_SUPPORT', language: ['c', 'cpp'])
endif

subdir('src')
subdir('fw-status')

if get_option('DEBUG_TOKEN_SUPPORT').enabled()
    subdir('debug_token')
endif

if get_option('IGX_FLASH_SUPPORT').enabled()
    subdir('nvidia_igx/igx')
endif

if get_option('SMCU_FLASH_SUPPORT').enabled()
    subdir('nvidia_igx/smcu')
endif

if get_option('IGX_FUSE_SUPPORT').enabled()
    subdir('nvidia_igx/igx_fuse')
endif

if get_option('GPU_OCP_RECOVERY_SUPPORT').enabled()
    subdir('recovery_tool/ocp_recovery_tool')
endif
subdir('recovery_tool/glacier_recovery_tool')

if get_option('tests').enabled()
    subdir('test')
endif

if get_option('SPI_WRITE_PROTECT_APP_SUPPORT').enabled()
    subdir('set-spi-wp')
endif

if get_option('MCU_RECOVERY_SUPPORT').enabled()
    subdir('recovery_tool/mcu_recovery_tool')
endif

if get_option('FLASHROM_WRAPPER_SUPPORT').enabled()
    boost = dependency('boost', modules: ['process'], version: '>=1.84.0')
    subdir('flashrom-wrapper')

    if get_option('FLASHROM_WRITE_SKIP_VERIFY').enabled()
        add_project_arguments(
            '-DFLASHROM_WRITE_SKIP_VERIFY',
            language: ['c', 'cpp'],
        )
    endif

    if get_option('FLASHROM_WRITE_USE_REF_FILE').enabled()
        add_project_arguments(
            '-DFLASHROM_WRITE_USE_REF_FILE',
            language: ['c', 'cpp'],
        )
        cdata.set_quoted(
            'FLASHROM_WRITE_REF_FILE',
            get_option('FLASHROM_WRITE_REF_FILE'),
        )
    endif
endif

if get_option('BIOS_EROT_SPI_SUPPORT').enabled()
    subdir('bios-erot-spi')
endif

if get_option('USBRCM_RECOVERY_SUPPORT').enabled()
    subdir('recovery_tool/usbrcm_recovery_tool')
endif

if get_option('USBDFU_RECOVERY_SUPPORT').enabled()
    subdir('recovery_tool/usbdfu_recovery_tool')
endif

if get_option('SPI_PROGRAMMER_SUPPORT').enabled()
    subdir('recovery_tool/spi_programmer_tool')
endif

if (
    get_option('CONNECTX_RECOVERY_SUPPORT').enabled()
    or get_option('NVSWITCH_RECOVERY_SUPPORT').enabled()
    or get_option('NVLINKMANAGEMENTNIC_RECOVERY_SUPPORT').enabled()
)
    subdir('recovery_tool/mst_recovery_tool')
endif

if get_option('DOT_KEYD_SUPPORT').enabled()
    subdir('dot-keyd')
endif

if get_option('NVSWITCH_CONFIG_SUPPORT').enabled()
    subdir('nvswitch-config')
endif

if get_option('PREBOOTDIAG_SUPPORT').enabled()
    subdir('prebootdiag')
endif

if get_option('PWRSEQ_MONITOR_SUPPORT').enabled()
    # No add_project_arguments() — meson forbids project-wide arguments
    # after earlier subdir() calls have declared executables. The daemon
    # is self-contained; the feature gate alone decides whether it builds.
    subdir('pwrseq-monitor')
endif
