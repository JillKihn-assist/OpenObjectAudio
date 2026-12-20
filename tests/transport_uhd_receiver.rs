// SPDX-License-Identifier: Apache-2.0
// Compiled with the two unmodified bitstream-decoders modules by transport_uhd_receiver.py.
#[allow(dead_code)]
mod iec;
#[allow(dead_code)]
mod iec61937;

use std::io::{self, Read, Write};

fn main() -> io::Result<()> {
    let mut args = std::env::args().skip(1);
    let mut sniffer = iec::Sniffer::new(
        args.next().unwrap().parse().unwrap(),
        args.next().unwrap().parse().unwrap(),
    );
    let mut dts = iec61937::Unwrapper::new();
    let mut wire = Vec::new();
    io::stdin().read_to_end(&mut wire)?;
    let mut output = io::BufWriter::new(io::stdout().lock());
    let mut words = Vec::new();
    let mut ranges = Vec::new();
    let mut native = Vec::new();

    // Split Pa from Pb, then feed whole carrier words across period boundaries.
    // The generic detector and the DTS-specific unwrapper see the same bytes.
    for chunk in std::iter::once(&wire[..2]).chain(wire[2..].chunks(2 * 509)) {
        dts.push_s16le(chunk);
        while let Some(packet) = dts.next_burst() {
            if let Some(frame) = packet.frame {
                native.push(frame.to_vec());
            }
        }
        let mut from = sniffer.pos();
        sniffer.push(chunk);
        words.extend(
            chunk
                .as_chunks::<2>()
                .0
                .iter()
                .map(|&w| u16::from_le_bytes(w)),
        );
        while let Some((start, end)) = sniffer.completed_since(from) {
            ranges.push((start, end));
            from = end;
        }
    }
    if sniffer.bursts >= 2 {
        assert_eq!(sniffer.kind(), Some(iec::Kind::Dts));
    }
    assert_eq!(sniffer.take_pause_frames(), 0);
    // Keep the dedicated unwrapper's result separate from generic IEC payloads.
    output.write_all(&dts.oversize.to_le_bytes())?;
    output.write_all(&(native.len() as u32).to_le_bytes())?;
    for frame in native {
        output.write_all(&(frame.len() as u32).to_le_bytes())?;
        output.write_all(&frame)?;
    }
    for (start, end) in ranges {
        let burst = iec::next_burst(&words, start as usize).unwrap();
        assert_eq!((burst.at as u64, burst.end as u64), (start, end));
        output.write_all(&(2 * start).to_le_bytes())?;
        output.write_all(&burst.pc.to_le_bytes())?;
        output.write_all(&(burst.bytes as u16).to_le_bytes())?;
        for word in burst.payload(&words).unwrap() {
            output.write_all(&word.to_be_bytes())?;
        }
    }
    output.flush()
}
