"""
Generate python312.zip — a frozen Python standard library for embedding.

Filters out unnecessary modules (tests, tkinter, turtle, etc.) to reduce size.
Also bundles pip from the source Python's site-packages for `icc python pip`.

Usage: python gen_pystdlib_zip.py <source_lib_dir> <output_zip_path>
"""
import os
import sys
import zipfile

# Directories and files to EXCLUDE from the stdlib zip
EXCLUDE_DIRS = {
    'test',           # CPython test suite
    'tests',          # Some packages have tests/ subdirs
    '__pycache__',    # Compiled bytecode
    'site-packages',  # User-installed packages (handled separately)
    'tkinter',        # GUI toolkit (not needed for headless scripts)
    'turtledemo',     # Turtle demo
    'ensurepip',      # pip installer (bundled separately)
    'venv',           # Virtual environment
    'idlelib',        # IDLE editor
    'distutils',      # Deprecated
    'pydoc_data',     # Pydoc HTML data
    'lib2to3',        # Python 2 to 3 conversion
    'msilib',         # Windows installer lib
}

EXCLUDE_PREFIXES = (
    'test_',          # test_support, test_xxx modules
    '_test',          # internal test modules
)

# Packages from site-packages to INCLUDE in the zip (for pip support)
INCLUDE_FROM_SITE_PACKAGES = {'pip'}

def should_include(path, filename):
    """Return True if this file should be included in the zip."""
    # Only .py files
    if not filename.endswith('.py'):
        return False
    # Exclude test modules
    for prefix in EXCLUDE_PREFIXES:
        if filename.startswith(prefix):
            return False
    return True

def should_include_dir(dirname):
    """Return True if this directory should be traversed."""
    return dirname not in EXCLUDE_DIRS


def patch_platformdirs_windows(source: str) -> str:
    """
    Patch pip's vendored platformdirs/windows.py to avoid winreg access
    in embedded/isolated mode. Replaces get_win_folder_from_registry with
    an environment-variable based implementation.
    """
    import re

    # Replace the get_win_folder_from_registry function body
    # Match from 'def get_win_folder_from_registry' to the next unindented line
    pattern = r'def get_win_folder_from_registry\(csidl_name: str\) -> str:.*?(?=\ndef |\Z)'
    replacement = '''def get_win_folder_from_registry(csidl_name: str) -> str:
    """Get folder from environment variables (embedded mode patch)."""
    import os
    _map = {
        'CSIDL_APPDATA': os.environ.get('APPDATA', ''),
        'CSIDL_COMMON_APPDATA': os.environ.get('PROGRAMDATA', ''),
        'CSIDL_LOCAL_APPDATA': os.environ.get('LOCALAPPDATA', ''),
        'CSIDL_PROFILE': os.environ.get('USERPROFILE', ''),
    }
    return _map.get(csidl_name, '')

'''
    patched = re.sub(pattern, replacement, source, flags=re.DOTALL)
    if patched == source:
        # Fallback: if regex didn't match, append the patch as a module-level override
        patched += '\n# Embedded mode patch: override registry access\n'
        patched += replacement
    return patched

def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <source_lib_dir> <output_zip>", file=sys.stderr)
        sys.exit(1)

    src_dir = sys.argv[1]
    out_zip = sys.argv[2]

    if not os.path.isdir(src_dir):
        print(f"Error: source lib dir not found: {src_dir}", file=sys.stderr)
        sys.exit(1)

    file_count = 0
    total_size = 0

    # Write zip (overwrite if exists)
    with zipfile.ZipFile(out_zip, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for root, dirs, files in os.walk(src_dir):
            # Filter directories in-place (prunes traversal)
            dirs[:] = sorted(d for d in dirs if should_include_dir(d))

            for f in sorted(files):
                if not should_include(root, f):
                    continue
                full_path = os.path.join(root, f)
                # Arc name: relative to src_dir, use forward slashes
                arc_name = os.path.relpath(full_path, src_dir).replace('\\', '/')
                try:
                    zf.write(full_path, arc_name)
                    file_count += 1
                    total_size += os.path.getsize(full_path)
                except Exception as e:
                    print(f"  skip {arc_name}: {e}", file=sys.stderr)

        # Bundle pip from site-packages (for `icc python pip install`)
        # pip is stored under site-packages/ in the source, but we need it
        # at the TOP level of the zip so zipimport can find it as `import pip`.
        site_packages = os.path.join(src_dir, 'site-packages')
        if os.path.isdir(site_packages):
            for pkg in INCLUDE_FROM_SITE_PACKAGES:
                pkg_dir = os.path.join(site_packages, pkg)
                if os.path.isdir(pkg_dir):
                    for root, dirs, files in os.walk(pkg_dir):
                        dirs[:] = [d for d in dirs if d != '__pycache__']
                        for f in sorted(files):
                            if f.endswith(('.pyc', '.so', '.dylib')):
                                continue
                            full_path = os.path.join(root, f)
                            arc_name = os.path.relpath(full_path, site_packages).replace('\\', '/')
                            # Patch platformdirs/windows.py to avoid registry access
                            if arc_name.endswith('platformdirs/windows.py'):
                                with open(full_path, 'r', encoding='utf-8') as pf:
                                    patched = pf.read()
                                patched = patch_platformdirs_windows(patched)
                                zf.writestr(arc_name, patched)
                                file_count += 1
                                print(f"  patched {arc_name}")
                            else:
                                zf.write(full_path, arc_name)
                                file_count += 1
                                total_size += os.path.getsize(full_path)
                    print(f"  bundled pip from {pkg_dir}")
                # Also include *.dist-info metadata at top level
                for entry in os.listdir(site_packages):
                    if entry.startswith(pkg + '-') and entry.endswith('.dist-info'):
                        dist_dir = os.path.join(site_packages, entry)
                        for f in os.listdir(dist_dir):
                            if f.endswith('.pyc'):
                                continue
                            full_path = os.path.join(dist_dir, f)
                            arc_name = os.path.relpath(full_path, site_packages).replace('\\', '/')
                            zf.write(full_path, arc_name)
                            file_count += 1

    zip_size = os.path.getsize(out_zip)
    print(f"OK: {out_zip} — {file_count} files, "
          f"source={total_size//1024}KB → zip={zip_size//1024}KB")

if __name__ == '__main__':
    main()
