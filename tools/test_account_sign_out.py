"""Exercise actual Settings decision branches and network-drained sign-out owner."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'src/apps/settings_menu_app.cpp').read_text()


def block(text, marker):
    start = text.index(marker)
    end = text.index('{', start) + 1
    depth = 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end]


service = (ROOT / 'src/services/account_info.cpp').read_text()
code = r'''
#include <cassert>
#include <cstdlib>
#include <cstring>
bool held=false,allow=true,saveOk=true;int clears=0,bondClears=0,returns=0,releases=0;
namespace core {namespace secrets {bool signOut(){assert(held);++clears;return saveOk;}}}
namespace hal {namespace ble {bool clearBonds(){assert(held);++bondClears;return true;}}}
namespace services {
namespace background_network {
struct RadioPause {enum class Result{Acquired,Busy};
 Result acquire(){held=allow;return allow?Result::Acquired:Result::Busy;}
 ~RadioPause(){if(held)++releases;held=false;}};
}
namespace account_info {
enum class SignOutResult{SignedOut,Busy,SaveFailed};
''' + block(service, 'SignOutResult signOut()') + r'''
}}
enum {SUB_MAIN,SUB_SIGN_OUT};int s_sub=SUB_MAIN;
bool s_signOutYes=false,s_needRedraw=false;const char* s_signOutError=nullptr;
namespace hal {namespace display {void markAllDirty(){}}}
namespace sfx {constexpr int kSfxAlarmNavigate=0;int plays=0;void play(int){++plays;}}
int s_resumeSub=-1, opened=0;
bool s_preserveMainSelection=false;
namespace apps { namespace connect_phone { int app; } }
struct NavHandler {
 static NavHandler& instance(){static NavHandler n;return n;}
 void push(int* app){assert(app==&apps::connect_phone::app); ++opened;}
};
void showMain(){++returns;s_sub=SUB_MAIN;}
''' + block(source, 'static void enterSignOut()') + r'''
void scroll(int steps){
''' + block(source, 'if(s_sub==SUB_SIGN_OUT)') + r'''
}
void enter(){
''' + block(source, 'if(s_sub == SUB_SIGN_OUT)') + r'''
}
int main(){
 for(int i=0;i<100;++i){
  enterSignOut();assert(!s_signOutYes&&!s_signOutError);
  const int before=clears;enter();assert(clears==before&&s_sub==SUB_MAIN);
  enterSignOut();scroll(1);assert(s_signOutYes);
  allow=false;enter();assert(clears==before&&s_sub==SUB_SIGN_OUT&&s_signOutError&&!held);
  allow=true;saveOk=false;enter();assert(clears==before+1&&s_sub==SUB_SIGN_OUT&&!held);
  assert(opened==i);saveOk=true;enter();assert(opened==i+1);assert(clears==before+2&&s_sub==SUB_MAIN&&!held);
  // Down selects Sign out, up returns to Stay signed in; no wrap-around, and
  // repeated scrolls in the same direction neither toggle nor re-click.
  enterSignOut();const int clicks=sfx::plays;scroll(-1);assert(!s_signOutYes&&sfx::plays==clicks);
  scroll(1);assert(s_signOutYes&&sfx::plays==clicks+1);scroll(3);assert(s_signOutYes&&sfx::plays==clicks+1);
  scroll(-2);assert(!s_signOutYes&&sfx::plays==clicks+2);
 }
 assert(releases==200);
 assert(bondClears==100);
}
'''
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    (path / 'test.cpp').write_text(code)
    subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined',
                    str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)

# The ordinary Back/chord tail returns every non-main submenu to Main, without
# invoking account mutation. Provisioning paths must all use the guarded owner.
chord = block(source, 'bool onChord()')
assert 'showMain();' in chord and 'signOut(' not in chord
for name in ('src/hal/hal_wifi.cpp', 'src/services/wifi_provision.cpp',
             'src/services/phone_link.cpp'):
    text = (ROOT / name).read_text()
    assert 'linkAccountIfUnlinked(' in text and 'secrets::setApiKey(' not in text, name
print('PASS 100 No/Yes/retry/re-entry cycles, directional no-wrap choice, network drain, and provisioning owner routing')
