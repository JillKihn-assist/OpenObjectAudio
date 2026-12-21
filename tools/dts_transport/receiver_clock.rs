// SPDX-License-Identifier: Apache-2.0
// Compile next to the pinned, unmodified bitstream-decoders iec.rs.
#[allow(dead_code)]
mod iec;

use std::io::{self, Read, Write};

fn main() -> io::Result<()> {
    let mut args = std::env::args().skip(1);
    let channels = args.next().unwrap().parse().unwrap();
    let rate = args.next().unwrap().parse().unwrap();
    let mut receiver = iec::Sniffer::new(channels, rate);
    let mut wire = Vec::new();
    io::stdin().read_to_end(&mut wire)?;
    let mut output = io::BufWriter::new(io::stdout().lock());
    let mut held = 0;
    let mut words = Vec::new();
    // Split Pa from Pb. Subsequent reads cross carrier frames and burst boundaries.
    for mut input in std::iter::once(&wire[..2]).chain(wire[2..].chunks(2 * 509)) {
        while !input.is_empty() {
            let mut from = receiver.pos();
            let (used, mark) = receiver.push_marked(input);
            assert!(used > 0 || mark.is_some());
            held += receiver.take_pause_frames();
            if let Some(event) = mark {
                eprintln!("{event:?} {} {held}", receiver.pos() / u64::from(channels));
            }
            words.extend(
                input[..used]
                    .as_chunks::<2>()
                    .0
                    .iter()
                    .copied()
                    .map(u16::from_le_bytes),
            );
            input = &input[used..];
            while let Some((at, end)) = receiver.completed_since(from) {
                let burst = iec::next_burst(&words, at as usize).unwrap();
                assert_eq!((burst.at as u64, burst.end as u64), (at, end));
                output.write_all(&(at * 2).to_le_bytes())?;
                output.write_all(&(burst.bytes as u16).to_le_bytes())?;
                for word in burst.payload(&words).unwrap() {
                    output.write_all(&word.to_be_bytes())?;
                }
                from = end;
            }
        }
    }
    assert_eq!(receiver.kind(), Some(iec::Kind::Dts));
    eprintln!("End {} {held}", receiver.pos() / u64::from(channels));
    output.flush()
}
