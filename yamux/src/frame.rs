// Copyright (c) 2018-2019 Parity Technologies (UK) Ltd.
//
// Licensed under the Apache License, Version 2.0 or MIT license, at your option.
//
// A copy of the Apache License, Version 2.0 is included in the software as
// LICENSE-APACHE and a copy of the MIT license is included in the software
// as LICENSE-MIT. You may also obtain a copy of the Apache License, Version 2.0
// at https://www.apache.org/licenses/LICENSE-2.0 and a copy of the MIT license
// at https://opensource.org/licenses/MIT.

pub mod header;
mod io;

use bytes::Bytes;
use futures::future::Either;
use header::{Data, GoAway, Header, Ping, StreamId, WindowUpdate};
use std::collections::VecDeque;
use std::{convert::TryInto, num::TryFromIntError};

pub use io::FrameDecodeError;
pub(crate) use io::Io;

/// A Yamux message frame consisting of header and body.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Frame<T> {
    header: Header<T>,
    body: VecDeque<Bytes>,
}

impl<T> Frame<T> {
    pub(crate) fn wire_len(&self) -> usize {
        header::HEADER_SIZE + self.body.iter().map(Bytes::len).sum::<usize>()
    }
    pub fn new(header: Header<T>) -> Self {
        Frame {
            header,
            body: VecDeque::new(),
        }
    }

    pub fn header(&self) -> &Header<T> {
        &self.header
    }

    pub fn header_mut(&mut self) -> &mut Header<T> {
        &mut self.header
    }

    /// Introduce this frame to the right of a binary frame type.
    pub(crate) fn right<U>(self) -> Frame<Either<U, T>> {
        Frame {
            header: self.header.right(),
            body: self.body,
        }
    }

    /// Introduce this frame to the left of a binary frame type.
    pub(crate) fn left<U>(self) -> Frame<Either<T, U>> {
        Frame {
            header: self.header.left(),
            body: self.body,
        }
    }
}

impl<A: header::private::Sealed> From<Frame<A>> for Frame<()> {
    fn from(f: Frame<A>) -> Frame<()> {
        Frame {
            header: f.header.into(),
            body: f.body,
        }
    }
}

impl Frame<()> {
    pub(crate) fn into_data(self) -> Frame<Data> {
        Frame {
            header: self.header.into_data(),
            body: self.body,
        }
    }

    pub(crate) fn into_window_update(self) -> Frame<WindowUpdate> {
        Frame {
            header: self.header.into_window_update(),
            body: self.body,
        }
    }

    pub(crate) fn into_ping(self) -> Frame<Ping> {
        Frame {
            header: self.header.into_ping(),
            body: self.body,
        }
    }
}

impl Frame<Data> {
    #[cfg(test)]
    pub fn data(id: StreamId, b: impl Into<Bytes>) -> Result<Self, TryFromIntError> {
        Self::data_chunks(id, VecDeque::from([b.into()]))
    }

    pub(crate) fn data_chunks(
        id: StreamId,
        body: VecDeque<Bytes>,
    ) -> Result<Self, TryFromIntError> {
        let length: usize = body.iter().map(Bytes::len).sum();
        Ok(Frame {
            header: Header::data(id, length.try_into()?),
            body,
        })
    }

    pub fn close_stream(id: StreamId, ack: bool) -> Self {
        let mut header = Header::data(id, 0);
        header.fin();
        if ack {
            header.ack()
        }

        Frame::new(header)
    }

    #[cfg(test)]
    pub fn body_chunks(&self) -> impl Iterator<Item = &[u8]> {
        self.body.iter().map(AsRef::as_ref)
    }
    pub fn body_len(&self) -> u32 {
        self.header.len().val()
    }
    pub fn into_body(self) -> VecDeque<Bytes> {
        self.body
    }
}

impl Frame<WindowUpdate> {
    pub fn window_update(id: StreamId, credit: u32) -> Self {
        Frame {
            header: Header::window_update(id, credit),
            body: VecDeque::new(),
        }
    }
}

impl Frame<Ping> {
    pub fn ping(id: u32) -> Self {
        let mut header = Header::ping(id);
        header.syn();

        Frame {
            header,
            body: VecDeque::new(),
        }
    }

    pub fn id(&self) -> u32 {
        self.header.id()
    }
}

impl Frame<GoAway> {
    pub fn term() -> Self {
        Frame {
            header: Header::term(),
            body: VecDeque::new(),
        }
    }

    pub fn protocol_error() -> Self {
        Frame {
            header: Header::protocol_error(),
            body: VecDeque::new(),
        }
    }
}
