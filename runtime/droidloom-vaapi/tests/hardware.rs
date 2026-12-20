#![cfg(feature = "vaapi")]
use std::{
    io::{Read, Write},
    process::{Command, Stdio},
};

fn checked(command: &mut Command) {
    let output = command.output().unwrap();
    assert!(
        output.status.success(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
}

#[test]
#[ignore = "requires an Intel/AMD VA-API render node, ffmpeg and ffprobe"]
fn h264_b_frames_flush_eos_and_pixel_reference() {
    let dir = tempfile::tempdir().unwrap();
    let stream = dir.path().join("bframes.h264");
    let reference = dir.path().join("reference.yuv");
    let node = std::env::var("DROIDLOOM_RENDER_NODE").unwrap_or("/dev/dri/renderD128".into());
    checked(
        Command::new("ffmpeg")
            .args([
                "-hide_banner",
                "-loglevel",
                "error",
                "-vaapi_device",
                &node,
                "-f",
                "lavfi",
                "-i",
                "testsrc2=size=128x96:rate=6",
                "-frames:v",
                "8",
                "-vf",
                "format=nv12,hwupload",
                "-c:v",
                "h264_vaapi",
                "-profile:v",
                "high",
                "-bf",
                "2",
                "-f",
                "h264",
            ])
            .arg(&stream),
    );
    checked(
        Command::new("ffmpeg")
            .args(["-hide_banner", "-loglevel", "error", "-i"])
            .arg(&stream)
            .args(["-pix_fmt", "yuv420p", "-f", "rawvideo"])
            .arg(&reference),
    );
    let packets = Command::new("ffprobe")
        .args([
            "-v",
            "error",
            "-show_packets",
            "-show_entries",
            "packet=pos,size",
            "-of",
            "json",
        ])
        .arg(&stream)
        .output()
        .unwrap();
    assert!(packets.status.success());
    let packets: serde_json::Value = serde_json::from_slice(&packets.stdout).unwrap();
    let input = std::fs::read(stream).unwrap();
    let expected = std::fs::read(reference).unwrap();
    let mut child = Command::new(env!("CARGO_BIN_EXE_droidloom-vaapi"))
        .args(["--render-node", &node])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .spawn()
        .unwrap();
    let mut send = child.stdin.take().unwrap();
    let mut receive = child.stdout.take().unwrap();
    let mut rpc = |operation: u32, id: u64, data: &[u8]| -> Vec<(u64, Vec<u8>)> {
        for value in [0x31564144_u32, operation, data.len() as u32, 0] {
            send.write_all(&value.to_le_bytes()).unwrap();
        }
        send.write_all(&id.to_le_bytes()).unwrap();
        send.write_all(data).unwrap();
        send.flush().unwrap();
        let mut frames = Vec::new();
        loop {
            let mut header = [0_u8; 24];
            receive.read_exact(&mut header).unwrap();
            let word = |offset| u32::from_le_bytes(header[offset..offset + 4].try_into().unwrap());
            assert_eq!(word(0), 0x31564144);
            assert_eq!(word(12), 0);
            assert!(word(8) <= 128 * 96 * 3 / 2 + 8);
            let mut body = vec![0; word(8) as usize];
            receive.read_exact(&mut body).unwrap();
            if word(4) == 7 {
                break;
            }
            assert_eq!(word(4), 6);
            assert_eq!(&body[..8], &[128, 0, 0, 0, 96, 0, 0, 0]);
            frames.push((
                u64::from_le_bytes(header[16..].try_into().unwrap()),
                body[8..].to_vec(),
            ));
        }
        frames
    };
    rpc(2, 0, &[]);
    // Run the same stream twice on one session, including draining then flushing.
    // Reused frame IDs must not leak frames from the previous decode generation.
    for _ in 0..2 {
        let mut frames = Vec::new();
        for (id, packet) in packets["packets"].as_array().unwrap().iter().enumerate() {
            let pos: usize = packet["pos"].as_str().unwrap().parse().unwrap();
            let size: usize = packet["size"].as_str().unwrap().parse().unwrap();
            frames.extend(rpc(3, id as u64, &input[pos..pos + size]));
        }
        frames.extend(rpc(4, 0, &[]));
        let pixels: Vec<u8> = frames
            .iter()
            .flat_map(|(_, pixels)| pixels.iter().copied())
            .collect();
        assert_eq!(pixels, expected);
        let mut ids: Vec<_> = frames.iter().map(|(id, _)| *id).collect();
        ids.sort_unstable();
        assert_eq!(ids, (0..8).collect::<Vec<_>>());
        rpc(5, 0, &[]);
    }
    drop(send);
    assert!(child.wait().unwrap().success());
}
