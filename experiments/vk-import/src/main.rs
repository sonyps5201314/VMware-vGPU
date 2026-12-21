//! 实测：Vulkan 能否以 HOST_ALLOCATION 导入几种宿主内存，并让 GPU 读写它。
//!
//! Reims 库在 Windows 上就是这样把 region 与客体 RAM 的视图交给 GPU 的（metal2vulkan-runtime 的
//! `import.rs`）。VMware 的客体 RAM 是 `.vmem` 文件映射的 section，与 QEMU 的 pagefile section 不同，
//! 这里把三种内存逐一试过：VirtualAlloc、pagefile section 的视图、文件 section 的视图。
//!
//! 用法：vk-import <临时文件目录>。每种内存输出一行结果。

use std::ffi::{CStr, c_void};
use std::ptr::null;

use ash::vk;
use windows_sys::Win32::Foundation::{CloseHandle, GENERIC_READ, GENERIC_WRITE, HANDLE, INVALID_HANDLE_VALUE};
use windows_sys::Win32::Storage::FileSystem::{
    CREATE_ALWAYS, CreateFileW, FILE_ATTRIBUTE_TEMPORARY, FILE_FLAG_DELETE_ON_CLOSE,
};
use windows_sys::Win32::System::Memory::{
    CreateFileMappingW, FILE_MAP_READ, FILE_MAP_WRITE, MEM_COMMIT, MEM_RESERVE, MapViewOfFile,
    PAGE_READWRITE, VirtualAlloc,
};

const LEN: usize = 64 << 20;

struct Gpu {
    _entry: ash::Entry,
    instance: ash::Instance,
    phys: vk::PhysicalDevice,
    device: ash::Device,
    queue: vk::Queue,
    family: u32,
    host: ash::ext::external_memory_host::Device,
    align: u64,
    name: String,
}

impl Gpu {
    unsafe fn new() -> Result<Gpu, String> {
        unsafe {
            let entry = ash::Entry::load().map_err(|e| format!("load vulkan: {e}"))?;
            let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_2);
            let instance = entry
                .create_instance(&vk::InstanceCreateInfo::default().application_info(&app), None)
                .map_err(|e| format!("instance: {e}"))?;
            let devices = instance.enumerate_physical_devices().map_err(|e| e.to_string())?;
            let phys = *devices
                .iter()
                .find(|&&d| {
                    instance.get_physical_device_properties(d).device_type
                        == vk::PhysicalDeviceType::DISCRETE_GPU
                })
                .or(devices.first())
                .ok_or("no GPU")?;
            let mut host_props = vk::PhysicalDeviceExternalMemoryHostPropertiesEXT::default();
            let mut props = vk::PhysicalDeviceProperties2::default().push_next(&mut host_props);
            instance.get_physical_device_properties2(phys, &mut props);
            let name = CStr::from_ptr(props.properties.device_name.as_ptr())
                .to_string_lossy()
                .into_owned();
            let align = host_props.min_imported_host_pointer_alignment;
            let family = instance
                .get_physical_device_queue_family_properties(phys)
                .iter()
                .position(|q| q.queue_flags.contains(vk::QueueFlags::TRANSFER) || q.queue_flags.contains(vk::QueueFlags::GRAPHICS))
                .ok_or("no queue")? as u32;
            let priorities = [1.0];
            let queues = [vk::DeviceQueueCreateInfo::default()
                .queue_family_index(family)
                .queue_priorities(&priorities)];
            let extensions = [ash::ext::external_memory_host::NAME.as_ptr()];
            let device = instance
                .create_device(
                    phys,
                    &vk::DeviceCreateInfo::default()
                        .queue_create_infos(&queues)
                        .enabled_extension_names(&extensions),
                    None,
                )
                .map_err(|e| format!("device (VK_EXT_external_memory_host): {e}"))?;
            let queue = device.get_device_queue(family, 0);
            let host = ash::ext::external_memory_host::Device::new(&instance, &device);
            Ok(Gpu { _entry: entry, instance, phys, device, queue, family, host, align, name })
        }
    }

    /// 导入 `ptr` 起的 `len` 字节，GPU 填充一段、复制一段，CPU 核对。返回结果描述。
    unsafe fn probe(&self, ptr: *mut c_void, len: usize) -> String {
        unsafe {
            if ptr.is_null() {
                return "map failed".into();
            }
            if (ptr as u64) % self.align != 0 || len as u64 % self.align != 0 {
                return format!("misaligned for {}", self.align);
            }
            let handle = vk::ExternalMemoryHandleTypeFlags::HOST_ALLOCATION_EXT;
            let mut host_props = vk::MemoryHostPointerPropertiesEXT::default();
            let r = (self.host.fp().get_memory_host_pointer_properties_ext)(
                self.device.handle(),
                handle,
                ptr,
                &mut host_props,
            );
            if r != vk::Result::SUCCESS {
                return format!("pointer properties: {r}");
            }
            let bits = host_props.memory_type_bits;
            if bits == 0 {
                return "no memory type takes it".into();
            }
            let mut external = vk::ExternalMemoryBufferCreateInfo::default().handle_types(handle);
            let buffer = match self.device.create_buffer(
                &vk::BufferCreateInfo::default()
                    .size(len as u64)
                    .usage(vk::BufferUsageFlags::TRANSFER_SRC | vk::BufferUsageFlags::TRANSFER_DST)
                    .push_next(&mut external),
                None,
            ) {
                Ok(b) => b,
                Err(e) => return format!("buffer: {e}"),
            };
            let need = self.device.get_buffer_memory_requirements(buffer);
            let index = (0..32).find(|i| bits & need.memory_type_bits & (1 << i) != 0);
            let Some(index) = index else {
                return format!("no common memory type: host {bits:#x}, buffer {:#x}", need.memory_type_bits);
            };
            let mut import = vk::ImportMemoryHostPointerInfoEXT::default()
                .handle_type(handle)
                .host_pointer(ptr);
            let memory = match self.device.allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(len as u64)
                    .memory_type_index(index)
                    .push_next(&mut import),
                None,
            ) {
                Ok(m) => m,
                Err(e) => return format!("import (type {index}, bits {bits:#x}): {e}"),
            };
            if let Err(e) = self.device.bind_buffer_memory(buffer, memory, 0) {
                return format!("bind: {e}");
            }
            let bytes = std::slice::from_raw_parts_mut(ptr.cast::<u8>(), len);
            for (i, b) in bytes[..4096].iter_mut().enumerate() {
                *b = i as u8;
            }
            let tail = len - 4096;
            let pool = self
                .device
                .create_command_pool(&vk::CommandPoolCreateInfo::default().queue_family_index(self.family), None)
                .unwrap();
            let cmd = self
                .device
                .allocate_command_buffers(
                    &vk::CommandBufferAllocateInfo::default().command_pool(pool).command_buffer_count(1),
                )
                .unwrap()[0];
            self.device.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default()).unwrap();
            self.device.cmd_fill_buffer(cmd, buffer, 4096, 4096, 0xA5A5_A5A5);
            self.device.cmd_copy_buffer(cmd, buffer, buffer, &[vk::BufferCopy { src_offset: 0, dst_offset: tail as u64, size: 4096 }]);
            self.device.end_command_buffer(cmd).unwrap();
            let cmds = [cmd];
            let submit = [vk::SubmitInfo::default().command_buffers(&cmds)];
            let r = self
                .device
                .queue_submit(self.queue, &submit, vk::Fence::null())
                .and_then(|_| self.device.queue_wait_idle(self.queue));
            let filled = bytes[4096..8192].iter().all(|&b| b == 0xA5);
            let copied = bytes[tail..].iter().enumerate().all(|(i, &b)| b == i as u8);
            self.device.destroy_command_pool(pool, None);
            self.device.destroy_buffer(buffer, None);
            self.device.free_memory(memory, None);
            match r {
                Err(e) => format!("submit: {e}"),
                Ok(()) => format!(
                    "imported (type {index}, bits {bits:#x}); gpu write seen by cpu: {filled}; gpu read of cpu bytes: {copied}"
                ),
            }
        }
    }
}

fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain([0]).collect()
}

unsafe fn section_view(file: HANDLE) -> *mut c_void {
    unsafe {
        let section = CreateFileMappingW(file, null(), PAGE_READWRITE, (LEN >> 32) as u32, LEN as u32, null());
        if section.is_null() {
            return std::ptr::null_mut();
        }
        let view = MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, LEN);
        CloseHandle(section);
        view.Value
    }
}

fn main() {
    let dir = std::env::args().nth(1).unwrap_or_else(|| ".".into());
    unsafe {
        let gpu = match Gpu::new() {
            Ok(g) => g,
            Err(e) => {
                println!("gpu: {e}");
                std::process::exit(1);
            }
        };
        println!("gpu: {}; minImportedHostPointerAlignment {}", gpu.name, gpu.align);
        let _ = gpu.phys;
        let _ = &gpu.instance;
        let alloc = VirtualAlloc(null(), LEN, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        println!("VirtualAlloc: {}", gpu.probe(alloc, LEN));
        let pagefile = section_view(INVALID_HANDLE_VALUE);
        println!("pagefile section view: {}", gpu.probe(pagefile, LEN));
        let path = wide(&format!("{dir}\\vk-import.tmp"));
        let file = CreateFileW(
            path.as_ptr(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            null(),
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
            std::ptr::null_mut(),
        );
        if file == INVALID_HANDLE_VALUE {
            println!("file section view: create file failed");
        } else {
            println!("file section view: {}", gpu.probe(section_view(file), LEN));
        }
    }
}
