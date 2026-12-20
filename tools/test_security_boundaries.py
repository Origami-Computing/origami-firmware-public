"""Host checks for widget path confinement and legacy Wi-Fi portal removal.
Requires a C++ compiler; does not contact or flash a device.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
assert not (root / 'src/services/wifi_portal.cpp').exists(), (
    'legacy Wi-Fi setup portal must remain removed in production firmware'
)
with tempfile.TemporaryDirectory() as directory:
    temp = Path(directory)
    source = temp / 'paths.cpp'
    source.write_text(r'''
#include "widgets/path_validation.h"
#include <cassert>
#include <string>
int main() {
 using widgets::validPathSegment;
 assert(validPathSegment("weather_today-2",31));
 assert(validPathSegment("12345678-abcd-1234-abcd-123456789abc",64));
 assert(validPathSegment(std::string(31,'a').c_str(),31));
 assert(!validPathSegment(std::string(32,'a').c_str(),31));
 assert(!validPathSegment(nullptr,31));
 for(auto s : {"", ".", "..", "../boot", "a/b", "a\\b", "%2e%2e", "a?b", "a#b", "a\nb"})
   assert(!validPathSegment(s,31));
}
''')
    subprocess.run(['c++', '-std=c++17', '-I', str(root/'include'), str(source), '-o', str(temp/'paths')], check=True)
    subprocess.run([str(temp/'paths')], check=True)
print('PASS path segments reject traversal, URL metacharacters and overlength input; legacy portal absent')
