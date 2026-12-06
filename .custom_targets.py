import os
import shutil
import re
import json
from version import *

Import("env")

def read_version():
    src = os.path.join(env["PROJECT_DIR"], "version.txt")

def copy_and_replace(src, dest):
    with open(src, "r") as src_file:
        #read the file contents
        file_contents = src_file.read()
        text_pattern = re.compile(re.escape("$version$"), 0)
        file_contents = text_pattern.sub(version, file_contents)
        with open(dest, "w") as dest_file:
            dest_file.seek(0)
            dest_file.truncate()
            dest_file.write(file_contents)

def get_manifest_paths():
    pioenv = env["PIOENV"]
    project_dir = env["PROJECT_DIR"]
    return {
        "fw_only_src": os.path.join(project_dir, "web", f"esp-web-tools-manifest-{pioenv}-firmware-only.json"),
        "fw_only_dst": os.path.join(project_dir, "releases", f"esp-web-tools-manifest-{pioenv}-firmware-only.json"),
        "full_src": os.path.join(project_dir, "web", f"esp-web-tools-manifest-{pioenv}.json"),
        "full_dst": os.path.join(project_dir, "releases", f"esp-web-tools-manifest-{pioenv}.json"),
    }

def load_manifest():
    paths = get_manifest_paths()
    if not os.path.exists(paths["full_src"]):
        return None
    with open(paths["full_src"], "r") as file:
        contents = re.sub(re.escape("$version$"), version, file.read())
        return json.loads(contents)

def copy_manifests_to_release(*args, **kwargs):
    paths = get_manifest_paths()
    if not os.path.exists(paths["full_src"]):
        print(f"skipping {env['PIOENV']}: manifest not found")
        return

    os.makedirs(os.path.join(env["PROJECT_DIR"], 'releases'), exist_ok=True)
    if os.path.exists(paths["fw_only_src"]):
        copy_and_replace(paths["fw_only_src"], paths["fw_only_dst"])
    copy_and_replace(paths["full_src"], paths["full_dst"])

def copy_firmware_to_release(*args, **kwargs):
    # Open and read the manifest
    manifest = load_manifest()
    if manifest is None:
        return

    os.makedirs(os.path.join(env["PROJECT_DIR"], 'releases'), exist_ok=True)

    #bootloader
    src = os.path.join(env["PROJECT_DIR"], env.GetBuildPath("$BUILD_DIR"), env.GetBuildPath("bootloader.bin"))
    dst = os.path.join(env["PROJECT_DIR"], 'releases', manifest["builds"][0]["parts"][0]["path"])
    print(src + " " + dst)
    shutil.copy(src, dst)

    #partitions
    src = os.path.join(env["PROJECT_DIR"], env.GetBuildPath("$BUILD_DIR"), env.GetBuildPath("partitions.bin"))
    dst = os.path.join(env["PROJECT_DIR"], 'releases', manifest["builds"][0]["parts"][1]["path"])
    print(src + " " + dst)
    shutil.copy(src, dst)

    #boot_app0, which the framework supplies rather than the build
    src = os.path.join(env.PioPlatform().get_package_dir("framework-arduinoespressif32"), "tools", "partitions", "boot_app0.bin")
    dst = os.path.join(env["PROJECT_DIR"], 'releases', manifest["builds"][0]["parts"][2]["path"])
    print(src + " " + dst)
    shutil.copy(src, dst)

    # firmware
    src = os.path.join(env["PROJECT_DIR"], env.GetBuildPath("$BUILD_DIR"), env.GetBuildPath("${PROGNAME}.bin"))
    dst = os.path.join(env["PROJECT_DIR"], 'releases', manifest["builds"][0]["parts"][3]["path"])
    print(src + " " + dst)
    shutil.copy(src, dst)

def copy_fs_to_release(*args, **kwargs):
    # Open and read the manifest
    manifest = load_manifest()
    if manifest is None:
        return

    os.makedirs(os.path.join(env["PROJECT_DIR"], 'releases'), exist_ok=True)
    src = os.path.join(env["PROJECT_DIR"], env.GetBuildPath("$BUILD_DIR"), env.GetBuildPath("${ESP32_FS_IMAGE_NAME}.bin"))
    dst = os.path.join(env["PROJECT_DIR"], 'releases', manifest["builds"][0]["parts"][4]["path"])
    print(src + " " + dst)
    shutil.copy(src, dst)

env.AddCustomTarget("release", [os.path.join("$BUILD_DIR", "${PROGNAME}.bin"), os.path.join("$BUILD_DIR", "${ESP32_FS_IMAGE_NAME}.bin")], [copy_manifests_to_release, copy_fs_to_release, copy_firmware_to_release])

def list_fs_contents(*args, **kwargs):
    # Open and read the manifest
    src = os.path.join(env["PROJECT_DIR"], env.GetBuildPath("$BUILD_DIR"), env.GetBuildPath("${ESP32_FS_IMAGE_NAME}.bin"))

    # Run esptool to merge images into a single binary
    env.Execute(
        " ".join(
            [
                "/Users/Nemesis/.platformio/packages/tool-mklittlefs/mklittlefs",
                "-l",
                src
            ]
        )
    )

env.AddCustomTarget(
    "listfs",
    None,
    list_fs_contents
)

env.AddCustomTarget(
    name="release_prologue",
    dependencies=None,
    actions=[
        "pio --version",
        "python --version"
    ],
    title="Prepare for Release",
    description="Prepare for release"
)