"""Import the bundled runtime's Python modules from one file of bytecode.

packaging/stage_python_runtime.py writes the bytecode of every module of the release runtime
into <runtime>/code.bin and removes the .pyc files. A worker start used to open more than a
thousand small files, and Windows checks each one when it is opened (antivirus, and in the
Store package the signed block map), so the first start after an install took from tens of
seconds to minutes. Here it opens this one file, and the sidecars share its pages.

Only where the bytecode comes from changes. A path hook serves the folders of the runtime, so
sys.path keeps its order, __file__ and __path__ name the same places as before, and a module
that is not in the file (extension modules, for one) is found by the normal finder.

The file is a header, the code objects and the index:
    MAGIC, bytecode magic number, index offset and size (<QQ), then marshalled code, then
    marshal({folder: {module: (offset, size, is package, file name)}})
Folders are relative to the runtime, with "/" between names. A folder that holds only other
folders is listed too: it may not exist on disk any more, as an installer copies only files.
"""
import _imp
import marshal
import os
import struct
import sys
from importlib.machinery import (EXTENSION_SUFFIXES, ExtensionFileLoader, FileFinder, ModuleSpec,
                                 SOURCE_SUFFIXES, SourceFileLoader, SourcelessFileLoader)
from importlib.util import MAGIC_NUMBER, spec_from_file_location

NAME = "code.bin"
MAGIC = b"chudware-code-1\n"
_HEADER = struct.Struct(f"<{len(MAGIC)}s{len(MAGIC_NUMBER)}sQQ")


def write(runtime: str, modules) -> None:
    """Write *runtime*/code.bin from (folder, module, is package, file name, code) rows, where
    code is a marshalled code object. Rows keep their order in the file."""
    index: dict = {}
    with open(os.path.join(runtime, NAME), "wb") as out:
        out.write(bytes(_HEADER.size))
        for folder, module, package, name, code in modules:
            index.setdefault(folder, {})[module] = (out.tell(), len(code), package, name)
            while "/" in folder:
                folder = folder.rpartition("/")[0]
                index.setdefault(folder, {})
            out.write(code)
        start = out.tell()
        table = marshal.dumps(index)
        out.write(table)
        out.seek(0)
        out.write(_HEADER.pack(MAGIC, MAGIC_NUMBER, start, len(table)))


class _Code:
    """Loader part that takes a module's code object from the file."""

    def __init__(self, fullname, path, data):
        super().__init__(fullname, path)
        self._data = data

    def get_code(self, fullname):
        return marshal.loads(self._data)


class _SourceLoader(_Code, SourceFileLoader):
    def get_code(self, fullname):
        code = super().get_code(fullname)
        # Tracebacks and inspect read the source beside it, wherever the app is installed.
        _imp._fix_co_filename(code, self.path)
        return code


class _SourcelessLoader(_Code, SourcelessFileLoader):
    pass


class _Finder(FileFinder):
    """FileFinder (so pkgutil still lists the folder) that looks in the file first."""

    def __init__(self, path, folders, data):
        super().__init__(path, (ExtensionFileLoader, EXTENSION_SUFFIXES),
                         (SourceFileLoader, SOURCE_SUFFIXES), (SourcelessFileLoader, [".pyc"]))
        self._folders = folders
        self._modules = folders[_key(path)]
        self._data = data

    def find_spec(self, fullname, target=None):
        module = fullname.rpartition(".")[2]
        found = self._modules.get(module)
        if found is None:
            spec = super().find_spec(fullname, target)
            folder = os.path.join(self.path, module)
            if spec is None and _key(folder) in self._folders:  # a package without __init__
                spec = ModuleSpec(fullname, None)
                spec.submodule_search_locations = [folder]
            return spec
        offset, size, package, name = found
        path = os.path.join(self.path, *name.split("/"))
        loader = _SourceLoader if name.endswith(".py") else _SourcelessLoader
        return spec_from_file_location(
            fullname, path, loader=loader(fullname, path, self._data[offset:offset + size]),
            submodule_search_locations=[os.path.dirname(path)] if package else None)


def _key(path: str) -> str:
    return os.path.normcase(os.path.normpath(path))


def install(runtime: str) -> bool:
    """Serve *runtime*'s modules from its code.bin. False when it has none that fits."""
    import mmap

    try:
        with open(os.path.join(runtime, NAME), "rb") as handle:
            mapped = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
        magic, version, start, size = _HEADER.unpack_from(mapped)
    except (OSError, ValueError, struct.error):
        return False
    if (magic, version) != (MAGIC, MAGIC_NUMBER):
        return False
    data = memoryview(mapped)
    folders = {_key(os.path.join(runtime, folder)): modules
               for folder, modules in marshal.loads(data[start:start + size]).items()}

    def hook(path):
        if not path or _key(path) not in folders:
            raise ImportError("not a folder of the bundled runtime", path=path)
        return _Finder(path, folders, data)

    sys.path_hooks.insert(0, hook)
    # The start-up imports already made plain finders for sys.path.
    for path in list(sys.path_importer_cache):
        if _key(path) in folders:
            del sys.path_importer_cache[path]
    return True
