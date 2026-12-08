use anyhow::{bail, Context, Result};
use libloading::Library;
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::fs::{self, File};
use std::io::Write;
use std::path::{Path, PathBuf};

type OpenFn = unsafe extern "C" fn(*const c_char) -> c_int;
type LookupFn = unsafe extern "C" fn(*const c_char, *mut u32, *mut c_int, *mut u64) -> c_int;
type ReadFn = unsafe extern "C" fn(u32, u64, *mut c_void, u64) -> u64;
type ListCallback = unsafe extern "C" fn(*mut c_void, *const c_char, c_int, u32, u64);
type ListFn = unsafe extern "C" fn(*const c_char, Option<ListCallback>, *mut c_void) -> c_int;

#[derive(Clone, Debug)]
pub struct Entry {
    pub path: String,
    pub is_dir: bool,
    pub size: u64,
    pub handle: u32,
}

pub struct PkgStream {
    _dependencies: Vec<Library>,
    _library: Library,
    open: OpenFn,
    lookup: LookupFn,
    read: ReadFn,
    list: ListFn,
    package: PathBuf,
}

struct ListContext {
    parent: String,
    entries: Vec<Entry>,
}

unsafe extern "C" fn list_callback(
    user: *mut c_void,
    name: *const c_char,
    is_dir: c_int,
    handle: u32,
    size: u64,
) {
    let context = unsafe { &mut *(user as *mut ListContext) };
    let name = if name.is_null() {
        String::new()
    } else {
        unsafe { CStr::from_ptr(name) }.to_string_lossy().into_owned()
    };
    let path = if context.parent.is_empty() {
        name
    } else {
        format!("{}/{}", context.parent.trim_end_matches('/'), name)
    };
    context.entries.push(Entry {
        path,
        is_dir: is_dir != 0,
        size,
        handle,
    });
}

impl PkgStream {
    pub fn new(library: &Path, package: &Path) -> Result<Self> {
        if !library.is_file() {
            bail!("libpkgstream was not found: {}", library.display());
        }
        if !package.is_file() {
            bail!("the selected FPKG does not exist: {}", package.display());
        }
        #[allow(unused_mut)]
        let mut dependencies = Vec::new();
        #[cfg(windows)]
        if let Some(parent) = library.parent() {
            for name in ["libwinpthread-1.dll", "libunwind.dll", "libc++.dll"] {
                let dependency = parent.join(name);
                if dependency.is_file() {
                    dependencies.push(unsafe { Library::new(&dependency) }
                        .with_context(|| format!("cannot load {}", dependency.display()))?);
                }
            }
        }
        let loaded = unsafe { Library::new(library) }
            .with_context(|| format!("cannot load {}", library.display()))?;
        unsafe {
            let open = *loaded
                .get::<OpenFn>(b"pkg_stream_open\0")
                .context("libpkgstream has no pkg_stream_open")?;
            let lookup = *loaded
                .get::<LookupFn>(b"pkg_stream_lookup\0")
                .context("libpkgstream has no pkg_stream_lookup")?;
            let read = *loaded
                .get::<ReadFn>(b"pkg_stream_read\0")
                .context("libpkgstream has no pkg_stream_read")?;
            let list = *loaded
                .get::<ListFn>(b"pkg_stream_list_path\0")
                .context("libpkgstream has no pkg_stream_list_path")?;
            Ok(Self {
                _dependencies: dependencies,
                _library: loaded,
                open,
                lookup,
                read,
                list,
                package: package.to_path_buf(),
            })
        }
    }

    pub fn open(&self) -> Result<()> {
        let path = CString::new(self.package.to_string_lossy().as_bytes())?;
        if unsafe { (self.open)(path.as_ptr()) } == 0 {
            bail!("libpkgstream could not open {}", self.package.display());
        }
        Ok(())
    }

    pub fn lookup(&self, path: &str) -> Option<Entry> {
        let path = CString::new(path).ok()?;
        let mut handle = 0u32;
        let mut is_dir = 0i32;
        let mut size = 0u64;
        let result = unsafe {
            (self.lookup)(
                path.as_ptr(),
                &mut handle,
                &mut is_dir,
                &mut size,
            )
        };
        (result != 0).then(|| Entry {
            path: path.to_string_lossy().into_owned(),
            is_dir: is_dir != 0,
            size,
            handle,
        })
    }

    pub fn list(&self, path: &str) -> Vec<Entry> {
        let Ok(cpath) = CString::new(path) else {
            return Vec::new();
        };
        let mut context = ListContext {
            parent: path.to_string(),
            entries: Vec::new(),
        };
        let result = unsafe {
            (self.list)(
                cpath.as_ptr(),
                Some(list_callback),
                &mut context as *mut _ as *mut c_void,
            )
        };
        if result != 0 {
            context.entries
        } else {
            Vec::new()
        }
    }

    pub fn lookup_ci(&self, path: &str) -> Option<Entry> {
        if let Some(entry) = self.lookup(path) {
            return Some(entry);
        }
        let mut current = String::new();
        for part in path.split('/').filter(|part| !part.is_empty()) {
            let entries = self.list(&current);
            let found = entries.into_iter().find(|entry| {
                entry
                    .path
                    .rsplit('/')
                    .next()
                    .is_some_and(|name| name.eq_ignore_ascii_case(part))
            })?;
            current = found.path.clone();
        }
        self.lookup(&current)
    }

    pub fn read(&self, entry: &Entry, offset: u64, length: usize) -> Result<Vec<u8>> {
        if length == 0 {
            return Ok(Vec::new());
        }
        let mut buffer = vec![0u8; length];
        let got = unsafe {
            (self.read)(
                entry.handle,
                offset,
                buffer.as_mut_ptr() as *mut c_void,
                length as u64,
            )
        };
        buffer.truncate(got as usize);
        Ok(buffer)
    }

    pub fn read_all(&self, entry: &Entry, limit: u64) -> Result<Vec<u8>> {
        if entry.size > limit {
            bail!("{} is larger than the {limit}-byte metadata limit", entry.path);
        }
        let mut output = Vec::with_capacity(entry.size as usize);
        let mut offset = 0u64;
        while offset < entry.size {
            let chunk = self.read(entry, offset, (entry.size - offset).min(1024 * 1024) as usize)?;
            if chunk.is_empty() {
                bail!("reading {} stopped at {offset} of {} bytes", entry.path, entry.size);
            }
            offset += chunk.len() as u64;
            output.extend_from_slice(&chunk);
        }
        Ok(output)
    }

    pub fn extract(&self, path: &str, destination: &Path) -> Result<u64> {
        let entry = self
            .lookup_ci(path)
            .ok_or_else(|| anyhow::anyhow!("{path} was not found in the package"))?;
        if entry.is_dir {
            bail!("{path} is a directory in the package");
        }
        if let Some(parent) = destination.parent() {
            fs::create_dir_all(parent)?;
        }
        let temporary = destination.with_file_name(format!(
            ".{}.tmp",
            destination.file_name().and_then(|name| name.to_str()).unwrap_or("pkg")
        ));
        let mut file = File::create(&temporary)?;
        let mut offset = 0u64;
        while offset < entry.size {
            let chunk = self.read(&entry, offset, (entry.size - offset).min(4 * 1024 * 1024) as usize)?;
            if chunk.is_empty() {
                bail!("reading {} stopped at {offset} of {} bytes", path, entry.size);
            }
            file.write_all(&chunk)?;
            offset += chunk.len() as u64;
        }
        file.flush()?;
        fs::rename(&temporary, destination)?;
        Ok(offset)
    }

    pub fn read_text(&self, path: &str, limit: u64) -> Result<String> {
        let entry = self
            .lookup_ci(path)
            .ok_or_else(|| anyhow::anyhow!("{path} was not found in the package"))?;
        let data = self.read_all(&entry, limit)?;
        Ok(String::from_utf8_lossy(&data).into_owned())
    }

    pub fn title(&self) -> (String, String, String) {
        let mut title_id = String::new();
        let mut version = String::new();
        let mut name = String::new();
        for path in ["sce_sys/param.json", "param.json", "app0/sce_sys/param.json"] {
            let Ok(text) = self.read_text(path, 2 * 1024 * 1024) else {
                continue;
            };
            if let Some(value) = text
                .split("\"titleId\"")
                .nth(1)
                .and_then(|rest| rest.split('"').nth(1))
            {
                title_id = value.to_string();
            }
            if let Some(value) = text
                .split("\"contentVersion\"")
                .nth(1)
                .and_then(|rest| rest.split('"').nth(1))
            {
                version = value.to_string();
            }
            if let Some(value) = text
                .split("\"titleName\"")
                .nth(1)
                .and_then(|rest| rest.split('"').nth(1))
            {
                name = value.to_string();
            }
            break;
        }
        (title_id, version, name)
    }
}
