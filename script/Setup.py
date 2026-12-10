import argparse
import os
import sys
import platform
import urllib.request
import zipfile
import tarfile
from pathlib import Path

# Configuration
VENDOR_DIR = Path("UHE/vendor/bin")
OS_NAME = platform.system().lower() # 'windows' or 'linux'

# List your heavy binary dependencies here.
# You can add GLFW, Box2D, etc. later when you have their precompiled binaries hosted.
DEPENDENCIES = {
    "windows": {
        "slang": "https://github.com/shader-slang/slang/releases/download/v2026.10/slang-2026.10-windows-x86_64.zip"
    },
    "linux": {
        "slang": "https://github.com/shader-slang/slang/releases/download/v2026.10/slang-2026.10-linux-x86_64.zip"
    }
}

# Fetched only when asked for (python script/Setup.py --mujoco): the optional
# MuJoCo physics backend, built with -DUHE_MUJOCO=ON (docs/BUILDING.md).
OPTIONAL_DEPENDENCIES = {
    "mujoco": {
        "windows": "https://github.com/google-deepmind/mujoco/releases/download/4.1.0/mujoco-4.1.0-windows-x86_64.zip",
        "linux": "https://github.com/google-deepmind/mujoco/releases/download/4.1.0/mujoco-4.1.0-linux-x86_64.tar.gz",
    }
}

def report_hook(count, block_size, total_size):
    if total_size > 0:
        percent = int(count * block_size * 100 / total_size)
        sys.stdout.write(f"\rDownloading... {percent}%")
        sys.stdout.flush()

def extract_file(filepath, dest_dir):
    print(f"\nExtracting {filepath.name} to {dest_dir}...")
    if filepath.name.endswith('.zip'):
        with zipfile.ZipFile(filepath, 'r') as zip_ref:
            zip_ref.extractall(dest_dir)
    elif filepath.name.endswith('.tar.gz'):
        with tarfile.open(filepath, 'r:gz') as tar_ref:
            tar_ref.extractall(dest_dir)
    # Some archives wrap everything in one versioned folder (mujoco-4.1.0/);
    # lift its contents so every dependency's files sit right in its folder.
    entries = list(dest_dir.iterdir())
    if len(entries) == 1 and entries[0].is_dir():
        wrapper = entries[0]
        for child in list(wrapper.iterdir()):
            child.rename(dest_dir / child.name)
        wrapper.rmdir()

def setup_dependencies(optional):
    print(f"Detected OS: {OS_NAME}")
    
    if OS_NAME not in DEPENDENCIES:
        print(f"Error: Unsupported OS '{OS_NAME}'. Only Windows and Linux are supported.")
        sys.exit(1)
        
    os_deps = dict(DEPENDENCIES[OS_NAME])
    for name in optional:
        os_deps[name] = OPTIONAL_DEPENDENCIES[name][OS_NAME]
    target_bin_dir = VENDOR_DIR / OS_NAME
    target_bin_dir.mkdir(parents=True, exist_ok=True)
    
    for dep_name, url in os_deps.items():
        dep_dir = target_bin_dir / dep_name
        if dep_dir.exists():
            print(f"Dependency '{dep_name}' already exists at {dep_dir}. Skipping.")
            continue
            
        print(f"Fetching {dep_name} from {url}...")
        temp_file = target_bin_dir / url.split('/')[-1]
        
        try:
            urllib.request.urlretrieve(url, temp_file, reporthook=report_hook)
            extract_file(temp_file, dep_dir)
            temp_file.unlink() # Cleanup zip file
            print(f"Successfully installed {dep_name}.")
        except Exception as e:
            print(f"\nFailed to download or extract {dep_name}: {e}")
            sys.exit(1)

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Fetch UHE's prebuilt binary dependencies.")
    parser.add_argument("--mujoco", action="store_true", help="also fetch MuJoCo, for -DUHE_MUJOCO=ON")
    args = parser.parse_args()

    # Ensure script is run from project root
    if not Path("UHE").exists():
        print("Error: Please run this script from the project root directory.")
        sys.exit(1)
        
    print("--- Starting UHE Dependency Setup ---")
    setup_dependencies(["mujoco"] if args.mujoco else [])
    print("--- Setup Complete ---")
