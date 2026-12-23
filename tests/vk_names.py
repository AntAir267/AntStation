"""python3 -I tests/vk_names.py PROGRAM...: fails when a built program links a Vulkan function that an older loader (1.2: Ubuntu
20.04) doesn't have, so it wouldn't start there; runtime/vk13.h fetches those by name. Reads the system's vulkan_core.h. Our own code."""
import re, subprocess, sys
since, cur = {}, ''
for line in open('/usr/include/vulkan/vulkan_core.h'):
    m = re.match(r'#define (VK_\w+) 1$', line)
    if m: cur = m[1]
    m = re.search(r'VKAPI_CALL (vk\w+)\(', line)
    if m: since[m[1]] = cur
# what loader 1.2 exports: core 1.0 to 1.2, the surface and swapchain extensions
OLD = ('VK_VERSION_1_0', 'VK_VERSION_1_1', 'VK_VERSION_1_2', 'VK_KHR_surface', 'VK_KHR_swapchain', 'VK_KHR_display', 'VK_KHR_display_swapchain')
bad = 0
for prog in sys.argv[1:]:
    out = subprocess.run(['nm', '-D', '--undefined-only', prog], check=True, capture_output=True, text=True).stdout
    names = re.findall(r'\bvk[A-Z]\w*', out)
    new = sorted(n for n in names if since.get(n) not in OLD)
    print('%s: %d Vulkan functions linked, %s' % (prog, len(names), 'all in loader 1.2' if not new else 'NOT in loader 1.2: ' + ' '.join(new)))
    bad |= bool(new) or not names
sys.exit(bad)
