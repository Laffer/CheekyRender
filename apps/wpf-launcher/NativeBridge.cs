using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace CheekyRender.WpfLauncher {
    // Native settings/lifecycle code runs on a dedicated thread inside this app. The WPF app
    // never duplicates the 3,584-byte native ControlBlockV1 ABI.
    internal sealed class NativeBridge : IDisposable {
        private const int WmApp = 0x8000;
        private const int ReloadMessage = WmApp + 0x310;
        private const int ActionMessage = WmApp + 0x311;
        private const int SmtoAbortIfHung = 2;
        private const int WmClose = 0x0010;
        private readonly Thread controllerThread;
        private Exception controllerError;
        [DllImport("CheekyRender.Native.dll", CallingConvention=CallingConvention.Winapi)]
        private static extern int RunController();
        private IntPtr hwnd;
        private IntPtr statusWindow;
        private IntPtr resolutionWindow, fetchWindow;
        [StructLayout(LayoutKind.Sequential)] private struct CopyData {
            internal IntPtr Kind;
            internal int Size;
            internal IntPtr Data;
        }
        [DllImport("user32.dll", SetLastError=true)] private static extern IntPtr SendMessageTimeout(
            IntPtr hwnd, uint msg, IntPtr wParam, ref CopyData data, uint flags, uint timeoutMs, out IntPtr result);

        [DllImport("user32.dll", CharSet=CharSet.Unicode)] private static extern IntPtr FindWindow(string cls, string title);
        [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
        [DllImport("user32.dll", SetLastError=true)] private static extern IntPtr SendMessageTimeout(IntPtr hwnd, uint msg,
            IntPtr wParam, IntPtr lParam, uint flags, uint timeoutMs, out IntPtr result);
        [DllImport("user32.dll")] private static extern bool PostMessage(IntPtr hwnd, uint msg, IntPtr wParam, IntPtr lParam);
        [DllImport("user32.dll")] private static extern IntPtr GetDlgItem(IntPtr hwnd, int id);
        [DllImport("user32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern IntPtr SendMessageTimeout(IntPtr hwnd, uint msg, IntPtr wParam,
            [Out] StringBuilder text, uint flags, uint timeoutMs, out IntPtr result);
        [DllImport("user32.dll")] private static extern bool IsWindow(IntPtr hwnd);
        [DllImport("user32.dll")] private static extern bool IsWindowEnabled(IntPtr hwnd);
        [DllImport("user32.dll")] private static extern bool IsWindowVisible(IntPtr hwnd);

        internal NativeBridge(IntPtr frontendWindow) {
            var native = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "CheekyRender.Native.dll");
            if (!File.Exists(native)) throw new FileNotFoundException(
                "CheekyRender.Native.dll is missing. Extract the complete release folder.",native);
            if(FindWindow("CheekyRenderControllerWindow",null)!=IntPtr.Zero)
                throw new InvalidOperationException("CheekyRender is already running.");
            controllerThread=new Thread(()=> {
                try {RunController();} catch(Exception error) {controllerError=error;}
            }) {Name="CheekyRender controller",IsBackground=false};
            controllerThread.SetApartmentState(ApartmentState.STA);
            controllerThread.Start();
            for (int i=0; i<100; i++) {
                if (!controllerThread.IsAlive) throw new InvalidOperationException("The native controller could not initialize.",controllerError);
                var found = FindWindow("CheekyRenderControllerWindow", null);
                if (found!=IntPtr.Zero) {
                    uint pid; GetWindowThreadProcessId(found, out pid);
                    if (pid == Process.GetCurrentProcess().Id) { hwnd=found; break; }
                }
                Thread.Sleep(60);
            }
            if (hwnd == IntPtr.Zero || !Call(ActionMessage, 9, 5000)) {
                throw new InvalidOperationException("The native launcher is missing the WPF bridge or could not initialize.");
            }
            IntPtr registered;
            if (SendMessageTimeout(hwnd,ActionMessage,(IntPtr)21,frontendWindow,SmtoAbortIfHung,5000,out registered)==IntPtr.Zero ||
                registered==IntPtr.Zero) {
                Close();
                throw new InvalidOperationException("Could not attach confirmation dialogs to the launcher window.");
            }
            statusWindow=Query(14);
            resolutionWindow=Query(18);
            fetchWindow=Query(19);
        }
        internal bool Active { get { return hwnd!=IntPtr.Zero && IsWindow(hwnd) && controllerThread.IsAlive; } }
        private IntPtr Query(int command) {
            IntPtr result;
            if (!Active || SendMessageTimeout(hwnd, ActionMessage, (IntPtr)command, IntPtr.Zero,
                SmtoAbortIfHung, 1000, out result)==IntPtr.Zero) return IntPtr.Zero;
            return result;
        }
        internal int SessionState { get { return Query(15).ToInt32(); } }
        internal int FetchState { get { return Query(20).ToInt32(); } }
        internal ulong AddressStatus { get { return unchecked((ulong)Query(22).ToInt64()); } }
        internal void FetchResolution() {
            if (!Call(ActionMessage,5))throw new IOException("Could not start the headset resolution query.");
        }
        internal void SetSetting(string key, string value) {
            var text=Marshal.StringToHGlobalUni(key+"="+value);
            try {
                var data=new CopyData {Kind=(IntPtr)0x43525331, Size=checked((key.Length+value.Length+2)*2), Data=text};
                IntPtr result;
                if (!Active || SendMessageTimeout(hwnd, 0x004A, IntPtr.Zero, ref data,
                    SmtoAbortIfHung, 15000, out result)==IntPtr.Zero || result==IntPtr.Zero)
                    throw new IOException("Could not save the setting. Check the runtime status and try again.");
            } finally {Marshal.FreeHGlobal(text);}
        }
        private bool Call(int msg, int action, uint ms = 5000) {
            IntPtr result;
            return Active && SendMessageTimeout(hwnd, (uint)msg, (IntPtr)action, IntPtr.Zero,
                SmtoAbortIfHung, ms, out result)!=IntPtr.Zero && result!=(IntPtr)0;
        }
        internal void Action(int command) {
            if (!Active || !PostMessage(hwnd, (uint)ActionMessage, (IntPtr)command, IntPtr.Zero))
                throw new IOException("Native launcher isn't responding.");
        }
        internal string ReadStatus() {
            if (!Active) return "Native launcher is no longer running.";
            var edit = statusWindow;
            if (edit == IntPtr.Zero) return "Waiting for runtime status...";
            var data = new StringBuilder(16000);
            // Read the controller-thread edit control using its stable HWND.
            IntPtr ignored;
            if (SendMessageTimeout(edit, 0x000D, (IntPtr)data.Capacity, data,
                SmtoAbortIfHung, 250, out ignored)==IntPtr.Zero) return "Waiting for native runtime status...";
            return data.ToString();
        }
        internal bool CanFetchResolution { get { return Active && IsWindowEnabled(fetchWindow); } }
        internal string ReadResolution() {
            if (!Active || resolutionWindow==IntPtr.Zero) return "";
            var data=new StringBuilder(256);
            IntPtr ignored;
            return SendMessageTimeout(resolutionWindow,0x000D,(IntPtr)data.Capacity,data,
                SmtoAbortIfHung,250,out ignored)==IntPtr.Zero ? "" : data.ToString();
        }
        internal void Close() {
            if (Active) PostMessage(hwnd, WmClose, IntPtr.Zero, IntPtr.Zero);
        }
        public void Dispose() { Close(); }
    }
}
