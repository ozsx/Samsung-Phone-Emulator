"""Bounded-scratch Samsung ZIP/TAR/LZ4 to sparse GPT disk conversion."""
import contextlib
import hashlib
import os
import shutil
import struct
import subprocess
import tarfile
import threading
import zipfile

BOOT_IMAGES = {"boot.img", "init_boot.img", "vendor_boot.img", "dtbo.img"}
CHUNK = 1024 * 1024
HOLE_UNIT = 64 * 1024


class VerifiedArchive:
    """Hash everything except Samsung's trailing MD5 line, without seeking."""
    def __init__(self, source, name):
        self.source, self.name = source, name
        self.digest = hashlib.md5()
        self.tail = b""

    def read(self, size=-1):
        data = self.source.read(size)
        self.tail += data
        if len(self.tail) > 1024:
            self.digest.update(self.tail[:-1024])
            self.tail = self.tail[-1024:]
        return data

    def finish(self):
        while self.read(CHUNK):
            pass
        trailer = self.tail[self.tail.rfind(b"\0") + 1:]
        fields = trailer.split()
        if len(fields) != 2 or len(fields[0]) != 32:
            raise ValueError("no MD5 trailer in " + self.name)
        self.digest.update(self.tail[:-len(trailer)])
        if self.digest.hexdigest().encode() != fields[0].lower():
            raise ValueError("MD5 mismatch in " + self.name)


@contextlib.contextmanager
def archive_members(bundle, name):
    with bundle.open(name) as source:
        verified = VerifiedArchive(source, name)
        with tarfile.open(fileobj=verified, mode="r|") as archive:
            yield archive
            # TAR stops at its end marker; ZIP CRC and Samsung MD5 cover the rest too.
            verified.finish()


@contextlib.contextmanager
def decoded(source, compressed):
    if not compressed:
        yield source
        return
    process = subprocess.Popen(["lz4", "-d", "-c", "-"], stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE)
    errors = []

    def feed():
        try:
            shutil.copyfileobj(source, process.stdin, CHUNK)
        except Exception as error:
            errors.append(error)
        finally:
            try:
                process.stdin.close()
            except BrokenPipeError:
                pass

    feeder = threading.Thread(target=feed, daemon=True)
    feeder.start()
    try:
        yield process.stdout
        while process.stdout.read(CHUNK):
            pass
        feeder.join()
        if process.wait() != 0:
            raise ValueError("LZ4 decompression failed")
        if errors:
            raise errors[0]
    finally:
        process.stdout.close()
        if process.poll() is None:
            process.terminate()
        process.wait()
        feeder.join()


def exact(source, size):
    data = bytearray()
    while len(data) < size:
        chunk = source.read(size - len(data))
        if not chunk:
            raise ValueError("truncated partition image")
        data.extend(chunk)
    return bytes(data)


def copy_nonzero(disk, position, data):
    # Small zero runs become holes even inside otherwise nonzero image chunks.
    for start in range(0, len(data), HOLE_UNIT):
        chunk = data[start:start + HOLE_UNIT]
        if chunk.count(0) != len(chunk):
            disk.seek(position + start)
            disk.write(chunk)


def write_image(api, disk, partition, source):
    header = source.read(28)
    offset, capacity = partition["start"], partition["size"]
    if len(header) < 4 or struct.unpack_from("<I", header)[0] != api.SPARSE_MAGIC:
        position = 0
        chunk = header
        while chunk:
            if position + len(chunk) > capacity:
                raise ValueError("image exceeds partition " + partition["name"])
            copy_nonzero(disk, offset + position, chunk)
            position += len(chunk)
            chunk = source.read(CHUNK)
        return position

    if len(header) != 28:
        raise ValueError("truncated sparse header")
    _, major, _, header_size, chunk_header_size, block_size, blocks, count, _ = struct.unpack("<IHHHHIIII", header)
    if major != 1 or header_size < 28 or chunk_header_size < 12 or not block_size:
        raise ValueError("invalid sparse header")
    if blocks * block_size > capacity:
        raise ValueError("sparse image exceeds partition " + partition["name"])
    exact(source, header_size - 28)
    position = 0
    consumed = header_size
    for _ in range(count):
        kind, _, chunk_blocks, total = struct.unpack_from("<HHII", exact(source, chunk_header_size))
        payload = total - chunk_header_size
        length = chunk_blocks * block_size
        if payload < 0 or position + length > blocks * block_size:
            raise ValueError("invalid sparse chunk length")
        consumed += total
        if kind == api.SPARSE_RAW:
            if payload != length:
                raise ValueError("invalid sparse RAW size")
            remaining = length
            while remaining:
                chunk = exact(source, min(CHUNK, remaining))
                copy_nonzero(disk, offset + position + length - remaining, chunk)
                remaining -= len(chunk)
        elif kind == api.SPARSE_FILL:
            if payload != 4 or length % 4:
                raise ValueError("invalid sparse FILL size")
            pattern = exact(source, 4)
            if pattern != b"\0" * 4:
                remaining = length
                filled = pattern * (CHUNK // 4)
                while remaining:
                    chunk = filled[:min(CHUNK, remaining)]
                    disk.seek(offset + position + length - remaining)
                    disk.write(chunk)
                    remaining -= len(chunk)
        elif kind == api.SPARSE_SKIP:
            if payload:
                raise ValueError("invalid sparse SKIP size")
        elif kind == api.SPARSE_CRC:
            if payload != 4 or length:
                raise ValueError("invalid sparse CRC size")
            exact(source, 4)
        else:
            raise ValueError("unknown sparse chunk type")
        position += length
    if position != blocks * block_size or source.read(1):
        raise ValueError("sparse image length mismatch")
    return consumed


class MeasuringDisk:
    """Estimate allocation with 1 MiB extents, allowing filesystem preallocation."""
    def __init__(self):
        self.position = 0
        self.extents = []

    @property
    def allocated(self):
        return sum(end - start for start, end in self.extents)

    def seek(self, position):
        self.position = position

    def write(self, data):
        unit = 1024 * 1024
        start = self.position // unit * unit
        end = (self.position + len(data) + unit - 1) // unit * unit
        merged = []
        for lo, hi in sorted(self.extents + [(start, end)]):
            if merged and lo <= merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
            else:
                merged.append((lo, hi))
        self.extents = merged
        self.position += len(data)


def build(api, zip_path, output, image_dir, measure=False):
    os.makedirs(image_dir, exist_ok=True)
    records = []
    with zipfile.ZipFile(zip_path) as bundle:
        archives = []
        for prefix in api.ARCHIVES:
            names = [name for name in bundle.namelist()
                     if os.path.basename(name).startswith(prefix) and name.endswith(".tar.md5")]
            if len(names) != 1:
                raise ValueError("expected one " + prefix + "*.tar.md5")
            archives.append(names[0])
        # CSC is small. Read PIT and userdata's expanded size before allocating GPT.
        api.step("reading partition layout from CSC")
        userdata_size = api.USERDATA_BYTES
        with archive_members(bundle, archives[-1]) as archive:
            for member in archive:
                if not member.isfile():
                    continue
                name = os.path.basename(member.name).removesuffix(".lz4")
                if not (name.endswith(".pit") or name == "userdata.img"):
                    continue
                with decoded(archive.extractfile(member), member.name.endswith(".lz4")) as source:
                    if name.endswith(".pit"):
                        with open(os.path.join(image_dir, name), "wb") as destination:
                            shutil.copyfileobj(source, destination, CHUNK)
                    else:
                        header = source.read(28)
                        if len(header) == 28 and struct.unpack_from("<I", header)[0] == api.SPARSE_MAGIC:
                            block_size, blocks = struct.unpack_from("<II", header, 12)
                            userdata_size = max(userdata_size, block_size * blocks)
                        else:
                            size = len(header)
                            for chunk in iter(lambda: source.read(CHUNK), b""):
                                size += len(chunk)
                            userdata_size = max(userdata_size, size)
        pit_name, pit = api.read_pit(image_dir)
        layout, total_blocks = api.plan_layout(pit, image_dir)
        # Replan if a supplied userdata image expands beyond the default.
        if userdata_size > api.USERDATA_BYTES:
            old = api.USERDATA_BYTES
            try:
                api.USERDATA_BYTES = api.align_up(userdata_size, api.BLOCK)
                layout, total_blocks = api.plan_layout(pit, image_dir)
            finally:
                api.USERDATA_BYTES = old
        by_file = {entry["file"]: entry["name"] for entry in pit if entry["file"]}
        partitions = {entry["name"]: entry for entry in layout}
        disk = MeasuringDisk() if measure else open(os.path.join(output, "disk.img"), "wb")
        try:
            if not measure:
                disk.truncate(total_blocks * api.BLOCK)
            table = api.gpt_entries(layout)
            crc = api.zlib.crc32(table) & 0xffffffff
            backup = total_blocks - 1 - api.ENTRY_BLOCKS
            disk.seek(0)
            disk.write(api.protective_mbr(total_blocks))
            disk.write(api.gpt_header(1, total_blocks - 1, 2, total_blocks, crc))
            disk.write(table)
            disk.seek(backup * api.BLOCK)
            disk.write(table)
            disk.write(api.gpt_header(total_blocks - 1, 1, backup, total_blocks, crc))
            written = set()
            for archive_name in archives:
                api.step("streaming and checking " + os.path.basename(archive_name))
                with archive_members(bundle, archive_name) as archive:
                    for member in archive:
                        if not member.isfile() or member.name.startswith("meta-data"):
                            continue
                        name = os.path.basename(member.name).removesuffix(".lz4")
                        partition = partitions.get(by_file.get(name))
                        if partition is None and name not in BOOT_IMAGES:
                            continue
                        if name in written:
                            raise ValueError("duplicate partition image " + name)
                        written.add(name)
                        api.step(("measuring " if measure else "writing ") + name)
                        with decoded(archive.extractfile(member), member.name.endswith(".lz4")) as source:
                            if name in BOOT_IMAGES:
                                saved = os.path.join(image_dir, name)
                                with open(saved, "wb") as destination:
                                    shutil.copyfileobj(source, destination, CHUNK)
                                size = os.path.getsize(saved)
                                if partition:
                                    with open(saved, "rb") as image:
                                        write_image(api, disk, partition, image)
                            else:
                                size = write_image(api, disk, partition, source)
                        if partition:
                            partition["source"] = name
                        records.append({"archive": os.path.basename(archive_name), "member": member.name,
                                        "file": name, "size": size})
            if measure:
                allocated = disk.allocated
            else:
                disk.flush()
                allocated = os.fstat(disk.fileno()).st_blocks * 512
        finally:
            if not measure:
                disk.close()
        api.step("disk %s: %.2f GiB allocated, %.2f GiB logical" %
                 ("upper bound" if measure else "written", allocated / 2**30, total_blocks * api.BLOCK / 2**30))
        return records, pit_name, layout, total_blocks, allocated
