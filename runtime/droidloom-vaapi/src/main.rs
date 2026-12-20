//! Per-connection, hardware-only H.264 decoder. systemd owns the listening socket.
use clap::Parser;
use std::{
    ffi::{CString, c_char, c_int, c_void},
    io::{self, Read, Write},
    ptr,
};

const MAGIC: u32 = 0x31564144; // DAV1, little endian.
const MAX_PACKET: usize = 4 * 1024 * 1024;
const CAPS: u32 = 1;
const OPEN: u32 = 2;
const PACKET: u32 = 3;
const DRAIN: u32 = 4;
const FLUSH: u32 = 5;
const FRAME: u32 = 6;
const DONE: u32 = 7;

#[derive(Parser)]
struct Args {
    /// Host VA-API DRM render node; independent of the Android graphics backend.
    #[arg(
        long,
        env = "DROIDLOOM_RENDER_NODE",
        default_value = "/dev/dri/renderD128"
    )]
    render_node: String,
    /// Probe the hardware without accepting any compressed data.
    #[arg(long)]
    probe: bool,
}

unsafe extern "C" {
    fn dlva_create(node: *const c_char) -> *mut c_void;
    fn dlva_destroy(decoder: *mut c_void);
    fn dlva_profiles(decoder: *mut c_void) -> u32;
    fn dlva_open(decoder: *mut c_void) -> c_int;
    fn dlva_flush(decoder: *mut c_void);
    fn dlva_decode(
        decoder: *mut c_void,
        data: *const u8,
        len: usize,
        id: u64,
        callback: extern "C" fn(*mut c_void, u64, u32, u32, *const u8, usize) -> c_int,
        context: *mut c_void,
    ) -> c_int;
}

struct Decoder(*mut c_void);
impl Drop for Decoder {
    fn drop(&mut self) {
        unsafe { dlva_destroy(self.0) };
    }
}

#[derive(Debug, PartialEq)]
struct Header {
    operation: u32,
    size: u32,
    status: u32,
    id: u64,
}
impl Header {
    fn read(input: &mut impl Read) -> io::Result<Option<Self>> {
        let mut data = [0_u8; 24];
        if input.read(&mut data[..1])? == 0 {
            return Ok(None);
        }
        input.read_exact(&mut data[1..])?;
        let word = |offset| u32::from_le_bytes(data[offset..offset + 4].try_into().unwrap());
        if word(0) != MAGIC {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid VA-API protocol magic",
            ));
        }
        Ok(Some(Self {
            operation: word(4),
            size: word(8),
            status: word(12),
            id: u64::from_le_bytes(data[16..24].try_into().unwrap()),
        }))
    }
    fn write(&self, output: &mut dyn Write) -> io::Result<()> {
        for word in [MAGIC, self.operation, self.size, self.status] {
            output.write_all(&word.to_le_bytes())?;
        }
        output.write_all(&self.id.to_le_bytes())
    }
}

struct FrameWriter<'a> {
    output: &'a mut dyn Write,
    error: Option<io::Error>,
}
extern "C" fn frame(
    context: *mut c_void,
    id: u64,
    width: u32,
    height: u32,
    data: *const u8,
    size: usize,
) -> c_int {
    // The synchronous C++ callback lends these bytes until it returns.
    let writer = unsafe { &mut *context.cast::<FrameWriter<'_>>() };
    if writer.error.is_some() {
        return -1;
    }
    let result = (|| {
        let expected = usize::try_from(width).unwrap() * usize::try_from(height).unwrap() * 3 / 2;
        if width == 0
            || height == 0
            || width > 4096
            || height > 4096
            || width % 2 != 0
            || height % 2 != 0
            || size != expected
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "unsupported decoded frame layout",
            ));
        }
        Header {
            operation: FRAME,
            size: (size + 8) as u32,
            status: 0,
            id,
        }
        .write(writer.output)?;
        writer.output.write_all(&width.to_le_bytes())?;
        writer.output.write_all(&height.to_le_bytes())?;
        writer
            .output
            .write_all(unsafe { std::slice::from_raw_parts(data, size) })
    })();
    if let Err(error) = result {
        writer.error = Some(error);
        -1
    } else {
        0
    }
}

fn session(input: &mut impl Read, output: &mut dyn Write, decoder: &Decoder) -> io::Result<()> {
    let mut opened = false;
    while let Some(header) = Header::read(input)? {
        // Validate before allocating or calling into a media parser.
        if header.status != 0
            || header.size as usize > MAX_PACKET
            || !matches!(header.operation, CAPS | OPEN | PACKET | DRAIN | FLUSH)
            || (header.operation != PACKET && header.size != 0)
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "invalid decoder request",
            ));
        }
        let mut data = vec![0; header.size as usize];
        input.read_exact(&mut data)?;
        let mut writer = FrameWriter {
            output,
            error: None,
        };
        let status = match header.operation {
            CAPS => {
                let profiles = if decoder.0.is_null() {
                    0
                } else {
                    unsafe { dlva_profiles(decoder.0) }
                };
                Header {
                    operation: CAPS,
                    size: 4,
                    status: 0,
                    id: header.id,
                }
                .write(writer.output)?;
                writer.output.write_all(&profiles.to_le_bytes())?;
                writer.output.flush()?;
                continue;
            }
            OPEN if !opened && !decoder.0.is_null() => {
                let result = unsafe { dlva_open(decoder.0) };
                opened = result == 0;
                result
            }
            FLUSH if opened => {
                unsafe { dlva_flush(decoder.0) };
                0
            }
            PACKET | DRAIN if opened => unsafe {
                dlva_decode(
                    decoder.0,
                    if header.operation == DRAIN {
                        ptr::null()
                    } else {
                        data.as_ptr()
                    },
                    data.len(),
                    header.id,
                    frame,
                    (&raw mut writer).cast(),
                )
            },
            _ => -1,
        };
        if let Some(error) = writer.error {
            return Err(error);
        }
        Header {
            operation: DONE,
            size: 0,
            status: u32::from(status < 0),
            id: header.id,
        }
        .write(output)?;
        output.flush()?;
        if status < 0 {
            return Ok(());
        }
    }
    Ok(())
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args = Args::parse();
    let node = CString::new(args.render_node)?;
    let decoder = Decoder(unsafe { dlva_create(node.as_ptr()) });
    if args.probe {
        let profiles = if decoder.0.is_null() {
            0
        } else {
            unsafe { dlva_profiles(decoder.0) }
        };
        println!("H.264 VA-API 8-bit profile mask: {profiles:#x}");
        if profiles == 0 {
            return Err("no usable VA-API H.264 decoder".into());
        }
        return Ok(());
    }
    session(&mut io::stdin().lock(), &mut io::stdout().lock(), &decoder)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn wire_header_is_little_endian_and_handles_truncation() {
        let h = Header {
            operation: PACKET,
            size: 12,
            status: 0,
            id: 0x123456789,
        };
        let mut bytes = Vec::new();
        h.write(&mut bytes).unwrap();
        assert_eq!(&bytes[..4], b"DAV1");
        assert_eq!(Header::read(&mut &bytes[..]).unwrap(), Some(h));
        for end in 1..24 {
            assert!(Header::read(&mut &bytes[..end]).is_err());
        }
        assert_eq!(Header::read(&mut &[][..]).unwrap(), None);
    }
    #[test]
    fn missing_hardware_advertises_nothing_and_rejects_open() {
        let mut request = Vec::new();
        for operation in [CAPS, OPEN] {
            Header {
                operation,
                size: 0,
                status: 0,
                id: 0,
            }
            .write(&mut request)
            .unwrap();
        }
        let mut response = Vec::new();
        session(&mut &request[..], &mut response, &Decoder(ptr::null_mut())).unwrap();
        let mut response = &response[..];
        assert_eq!(
            Header::read(&mut response).unwrap().unwrap().operation,
            CAPS
        );
        let mut mask = [0; 4];
        response.read_exact(&mut mask).unwrap();
        assert_eq!(mask, [0; 4]);
        assert_eq!(Header::read(&mut response).unwrap().unwrap().status, 1);
    }
    #[test]
    fn rejects_oversized_and_unopened_packets_before_decode() {
        for size in [0, MAX_PACKET as u32 + 1] {
            let mut input = Vec::new();
            Header {
                operation: PACKET,
                size,
                status: 0,
                id: 0,
            }
            .write(&mut input)
            .unwrap();
            let mut output = Vec::new();
            let result = session(&mut &input[..], &mut output, &Decoder(ptr::null_mut()));
            if size == 0 {
                assert_eq!(Header::read(&mut &output[..]).unwrap().unwrap().status, 1);
            } else {
                assert!(result.is_err());
            }
        }
    }
}
