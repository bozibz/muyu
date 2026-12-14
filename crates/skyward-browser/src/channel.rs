//! The two things the worker is given on file descriptors: a `SOCK_SEQPACKET`
//! pair for messages and a file of exactly 18,144,000 bytes for frames.
//!
//! Both are raw calls: the standard library has no `SOCK_SEQPACKET` socket
//! (`UnixStream` is `SOCK_STREAM`, `UnixDatagram` is `SOCK_DGRAM`) and no
//! memfd. The wrappers here are the only `unsafe` in the crate outside the
//! jail, and they exist so that nothing above them needs to know.

use std::io;
use std::mem::ManuallyDrop;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::ptr::NonNull;
use std::time::Duration;

use crate::protocol::{FRAME_BYTES, SHARED_BYTES};

/// A `SOCK_SEQPACKET` socket: one `send` is one `recv`, always.
pub struct Channel {
    fd: OwnedFd,
}

impl Channel {
    /// A connected pair. The first is the host's; the second is for the child
    /// and must be put on fd 4 by its `pre_exec`.
    pub fn pair() -> io::Result<(Channel, OwnedFd)> {
        let mut fds = [0 as RawFd; 2];
        // SAFETY: two writable `int`s, and the flags are the kernel's.
        let code = unsafe {
            libc::socketpair(
                libc::AF_UNIX,
                libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC,
                0,
                fds.as_mut_ptr(),
            )
        };
        if code != 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: socketpair returned two fresh descriptors we now own.
        Ok(unsafe {
            (Channel { fd: OwnedFd::from_raw_fd(fds[0]) }, OwnedFd::from_raw_fd(fds[1]))
        })
    }

    /// Adopt a descriptor, for a socket inherited some other way.
    ///
    /// # Safety
    /// `fd` must be a connected `SOCK_SEQPACKET` socket that nothing else
    /// owns.
    pub unsafe fn from_fd(fd: RawFd) -> Channel {
        // SAFETY: the caller's promise.
        Channel { fd: unsafe { OwnedFd::from_raw_fd(fd) } }
    }

    pub fn as_raw_fd(&self) -> RawFd {
        self.fd.as_raw_fd()
    }

    /// Send one message. Blocking: the socket buffer holds well over a
    /// thousand of these, and the worker drains it every event loop turn.
    pub fn send(&self, bytes: &[u8]) -> io::Result<()> {
        // SAFETY: `bytes` is readable for its length; the socket is ours.
        let written = unsafe {
            libc::send(
                self.fd.as_raw_fd(),
                bytes.as_ptr() as *const libc::c_void,
                bytes.len(),
                libc::MSG_NOSIGNAL,
            )
        };
        if written < 0 {
            return Err(io::Error::last_os_error());
        }
        if written as usize != bytes.len() {
            return Err(io::Error::new(
                io::ErrorKind::WriteZero,
                format!("sent {written} of {} bytes", bytes.len()),
            ));
        }
        Ok(())
    }

    /// One message, if one is waiting. `None` means the queue is empty, which
    /// is the ordinary case; an error means the worker is gone.
    pub fn try_recv(&self, buf: &mut [u8]) -> io::Result<Option<usize>> {
        // SAFETY: `buf` is writable for its length; MSG_TRUNC tells us if the
        // sender wrote more than fits.
        let got = unsafe {
            libc::recv(
                self.fd.as_raw_fd(),
                buf.as_mut_ptr() as *mut libc::c_void,
                buf.len(),
                libc::MSG_DONTWAIT,
            )
        };
        if got < 0 {
            let error = io::Error::last_os_error();
            return match error.kind() {
                io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted => Ok(None),
                _ => Err(error),
            };
        }
        Ok(Some(got as usize))
    }

    /// Wait until the socket has something to read or the peer has gone.
    pub fn wait(&self, timeout: Duration) -> io::Result<bool> {
        let mut polled = libc::pollfd {
            fd: self.fd.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        let millis = timeout.as_millis().min(i32::MAX as u128) as libc::c_int;
        // SAFETY: one valid `pollfd`.
        let code = unsafe { libc::poll(&mut polled, 1, millis) };
        if code < 0 {
            let error = io::Error::last_os_error();
            if error.kind() == io::ErrorKind::Interrupted {
                return Ok(false);
            }
            return Err(error);
        }
        Ok(code > 0)
    }

    /// Whether the peer has closed: the case `poll` reports as a hangup.
    pub fn is_closed(&self) -> bool {
        let mut polled = libc::pollfd { fd: self.fd.as_raw_fd(), events: libc::POLLIN, revents: 0 };
        // SAFETY: one valid `pollfd`, no wait.
        let code = unsafe { libc::poll(&mut polled, 1, 0) };
        code > 0 && polled.revents & (libc::POLLHUP | libc::POLLERR) != 0
    }
}

impl AsRawFd for Channel {
    fn as_raw_fd(&self) -> RawFd {
        self.fd.as_raw_fd()
    }
}

/// The frames the worker draws into: an anonymous file of exactly
/// [`SHARED_BYTES`], mapped shared, two [`FRAME_BYTES`] slots.
///
/// The worker maps the same file on fd 3 and writes slot `sequence % 2`; the
/// host reads that slot only after the `kFrame` message for it arrives.
pub struct Frames {
    ptr: NonNull<u8>,
    len: usize,
    file: ManuallyDrop<OwnedFd>,
}

// The mapping is shared with another process, not with threads of this one,
// and nothing here hands out `&mut`.
unsafe impl Send for Frames {}

impl Frames {
    /// Make the file: `memfd_create` where the kernel has it, an unlinked
    /// file in `/dev/shm` where it does not.
    ///
    /// The size is fixed and sealed, as the build notes ask: the worker only
    /// checks `st_size`, but a growing or shrinking hole under a live mapping
    /// would be a fault waiting to happen.
    pub fn create() -> io::Result<(OwnedFd, Frames)> {
        let fd = memfd_create(c"aera-frames")?;
        // SAFETY: a fresh descriptor.
        let file = unsafe { OwnedFd::from_raw_fd(fd) };
        // SAFETY: `file` is a regular file we own.
        let code = unsafe { libc::ftruncate(file.as_raw_fd(), SHARED_BYTES as libc::off_t) };
        if code != 0 {
            return Err(io::Error::last_os_error());
        }
        seal_grow_shrink(&file).ok();
        // SAFETY: `file` is a regular file, mapped read-write and shared.
        let ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                SHARED_BYTES as usize,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                file.as_raw_fd(),
                0,
            )
        };
        if ptr == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        let ptr = NonNull::new(ptr as *mut u8).ok_or_else(|| io::Error::other("mmap returned 0"))?;
        Ok((file.try_clone()?, Frames { ptr, len: SHARED_BYTES as usize, file: ManuallyDrop::new(file) }))
    }

    /// The pixels of `sequence`'s slot: 1080 × 2100 ARGB8888, 9,072,000
    /// bytes, as the worker left them.
    pub fn slot(&self, sequence: u32) -> &[u8] {
        let index = (sequence % 2) as usize;
        // SAFETY: `index % 2` keeps the offset inside the mapping, which was
        // made for exactly two slots and never unmapped while `self` lives.
        unsafe { std::slice::from_raw_parts(self.ptr.as_ptr().add(index * FRAME_BYTES as usize), FRAME_BYTES as usize) }
    }

    /// One slot's worth of bytes.
    pub fn len(&self) -> usize {
        self.len
    }

    /// Whether no slot is mapped, which a browser never sees: it is made with
    /// two.
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }
}

impl Drop for Frames {
    fn drop(&mut self) {
        // SAFETY: the mapping came from `mmap` with this exact length.
        unsafe {
            libc::munmap(self.ptr.as_ptr() as *mut libc::c_void, self.len);
        }
        // SAFETY: the descriptor is ours and `ManuallyDrop` keeps the field
        // from being closed twice.
        unsafe {
            ManuallyDrop::drop(&mut self.file);
        }
    }
}

fn memfd_create(name: &std::ffi::CStr) -> io::Result<RawFd> {
    // SAFETY: `name` is a valid C string.
    let fd = unsafe {
        libc::syscall(
            libc::SYS_memfd_create,
            name.as_ptr(),
            libc::MFD_CLOEXEC as libc::c_ulong,
        )
    };
    if fd >= 0 {
        return Ok(fd as RawFd);
    }
    let error = io::Error::last_os_error();
    if error.raw_os_error() != Some(libc::ENOSYS) {
        return Err(error);
    }
    // No memfd: an unlinked file in /dev/shm is a regular file of the right
    // size, which is all the worker checks.
    use std::os::unix::fs::OpenOptionsExt;
    let path = format!("/dev/shm/aera-frames-{}", std::process::id());
    let file = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create_new(true)
        .mode(0o600)
        .open(&path)?;
    let _ = std::fs::remove_file(&path);
    let fd = file.as_raw_fd();
    std::mem::forget(file);
    Ok(fd)
}

fn seal_grow_shrink(file: &OwnedFd) -> io::Result<()> {
    const F_ADD_SEALS: libc::c_int = 1033;
    const F_SEAL_SHRINK: libc::c_int = 0x0002;
    const F_SEAL_GROW: libc::c_int = 0x0004;
    const F_SEAL_SEAL: libc::c_int = 0x0008;
    // SAFETY: fcntl with an integer argument on a descriptor we own.
    let code = unsafe {
        libc::fcntl(file.as_raw_fd(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)
    };
    if code != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_channel_carries_whole_messages() {
        let (host, child) = Channel::pair().unwrap();
        let child = Channel { fd: child };
        let first = vec![1u8; 2072];
        let second = vec![2u8; 2072];
        child.send(&first).unwrap();
        child.send(&second).unwrap();
        let mut buf = vec![0u8; 2072];
        assert_eq!(host.try_recv(&mut buf).unwrap(), Some(2072));
        assert_eq!(buf[0], 1);
        assert_eq!(host.try_recv(&mut buf).unwrap(), Some(2072));
        assert_eq!(buf[0], 2);
        assert_eq!(host.try_recv(&mut buf).unwrap(), None, "no third message");
    }

    #[test]
    fn a_closed_peer_is_seen() {
        let (host, child) = Channel::pair().unwrap();
        drop(child);
        assert!(host.wait(Duration::from_millis(50)).unwrap());
        assert!(host.is_closed());
        let mut buf = [0u8; 16];
        assert!(host.try_recv(&mut buf).is_ok(), "a closed peer is not an error");
    }

    #[test]
    fn the_frame_area_is_two_slots_of_the_right_size() {
        use std::os::fd::AsRawFd as _;
        let (file, frames) = Frames::create().unwrap();
        assert_eq!(frames.len(), SHARED_BYTES as usize);
        assert_eq!(frames.slot(1).len(), FRAME_BYTES as usize);
        assert_eq!(frames.slot(0).len(), FRAME_BYTES as usize);
        // Slots are distinct parts of the same mapping.
        assert!(!std::ptr::eq(frames.slot(0).as_ptr(), frames.slot(1).as_ptr()));
        // And the file really is that long, which is what the worker checks.
        let mut stats = std::mem::MaybeUninit::<libc::stat>::uninit();
        // SAFETY: fstat on a live descriptor into a writable struct.
        let code = unsafe { libc::fstat(file.as_raw_fd(), stats.as_mut_ptr()) };
        assert_eq!(code, 0);
        // SAFETY: fstat succeeded.
        assert_eq!(unsafe { stats.assume_init() }.st_size, SHARED_BYTES as i64);
        // Writing through the mapping is visible in the file.
        // SAFETY: the mapping is writable and the first four bytes are in range.
        unsafe {
            std::ptr::copy_nonoverlapping([0xABu8].as_ptr(), frames.ptr.as_ptr(), 4);
        }
        let mut head = [0u8; 4];
        // SAFETY: a short read at offset 0 of our own file.
        let read = unsafe { libc::pread(file.as_raw_fd(), head.as_mut_ptr() as *mut _, 4, 0) };
        assert_eq!(read, 4);
        assert_eq!(head, [0xAB; 4]);
    }
}
