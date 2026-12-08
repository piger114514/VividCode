"""Collect current VC IntelliSense inputs without invoking Compile, Link or Restore."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from analyzer import atomic_json, reject_links, split_command


def member_projects(entry, selected):
    if entry.suffix.lower() == '.vcxproj':
        return [(entry, selected)]
    text = entry.read_text(encoding='utf-8-sig')
    mappings = dict(re.findall(r'^\s*(\{[^}]+\}\.[^\r\n=]+?)\.ActiveCfg\s*=\s*([^\r\n]+)', text, re.M | re.I))
    mappings = {k.casefold(): v.strip() for k, v in mappings.items()}
    projects = []
    for name, guid in re.findall(r'^\s*Project\("[^"]+"\)\s*=\s*"[^"]*",\s*"([^"]+\.vcxproj)",\s*"([^"]+)"', text, re.M | re.I):
        configuration = mappings.get(f'{guid}.{selected}'.casefold())
        if configuration or not mappings:
            projects.append((entry.parent / name, configuration or selected))
    return projects


def generate_database(root, entry, selected, destination):
    target = Path(__file__).with_name('VividCode.DesignTime.targets').resolve()
    vswhere = Path(os.environ['ProgramFiles(x86)']) / 'Microsoft Visual Studio/Installer/vswhere.exe'
    if not vswhere.is_file():
        raise ValueError('Visual Studio C++ Build Tools with MSBuild are required.')
    result = subprocess.run([str(vswhere), '-latest', '-products', '*', '-requires',
                             'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-utf8', '-property', 'installationPath'],
                            capture_output=True, timeout=15, check=True)
    msbuild = Path(result.stdout.decode('utf-8-sig').strip()) / 'MSBuild/Current/Bin/MSBuild.exe'
    if not msbuild.is_absolute() or not msbuild.is_file():
        raise ValueError('MSBuild with the Visual C++ workload was not found.')
    commands = []
    for project, config in member_projects(entry, selected):
        reject_links(project)
        project = project.resolve()
        if not project.is_relative_to(root):
            raise ValueError(f'Solution member is outside the open project: {project}')
        if not re.fullmatch(r"[\w .+()-]+\|[\w .+()-]+", config):
            raise ValueError(f'Invalid Configuration|Platform: {config}')
        name, platform = config.split('|')
        with tempfile.TemporaryDirectory(prefix='vividcode-msbuild-') as temp:
            output = Path(temp) / 'inputs.json'
            args = [str(msbuild), str(project), '-nologo', '-v:q', '-nr:false',
                    '-p:DesignTimeBuild=true', '-p:BuildingInsideVisualStudio=true', '-p:BuildProjectReferences=false',
                    '-p:Configuration=' + name, '-p:Platform=' + platform,
                    '-p:SolutionDir=' + entry.parent.as_posix() + '/',
                    '-p:ForceImportAfterCppTargets=' + str(target), '-t:VividCodeAnalysisInputs',
                    '-getItem:VividCodeGroup,ClCompile', '-getProperty:IncludePath,ExternalIncludePath',
                    '-getResultOutputFile:' + str(output)]
            result = subprocess.run(args, cwd=project.parent, capture_output=True, timeout=90)
            if result.returncode or not output.exists():
                raise ValueError((result.stdout + result.stderr).decode('utf-8', errors='replace')[-4000:])
            data = json.loads(output.read_text(encoding='utf-8-sig'))
        active = {Path(item['FullPath']).resolve() for item in data['Items']['ClCompile']
                  if item.get('ExcludedFromBuild', '').lower() != 'true'}
        includes = []
        for key in ('IncludePath', 'ExternalIncludePath'):
            for path in data['Properties'][key].split(';'):
                if path.strip() and path not in includes:
                    includes.append(path)
        for group in data['Items']['VividCodeGroup']:
            args = split_command('cl.exe ' + group['Options'])
            # libclang parses the source including its textual PCH header.
            args = [a for a in args if not a.startswith(('/Yu', '/Yc', '/Fp'))]
            args += ['--target=' + {'win32': 'i686', 'x64': 'x86_64', 'arm64': 'aarch64', 'arm': 'armv7'}.get(platform.lower(), platform) + '-pc-windows-msvc']
            for path in includes:
                args.extend(['/imsvc', path])
            for filename in group['Sources'].split(';'):
                file = Path(filename).resolve()
                if file in active and file.suffix.lower() in {'.cpp', '.c', '.cxx', '.cc', '.c++'}:
                    commands.append(dict(file=str(file), directory=group.get('WorkingDir') or str(project.parent), arguments=args + [str(file)]))
    if not commands:
        raise ValueError(f'No current C/C++ compilation units for {selected} in {entry}.')
    atomic_json(destination, commands)
