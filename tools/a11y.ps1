# Lists what a screen reader sees in the FluxOMT window, through Microsoft Active Accessibility.
#   -Keys : virtual-key codes sent to the window first (9 = Tab, 32 = Space), e.g. -Keys 9,9,9
param([int[]]$Keys = @())
Add-Type -ReferencedAssemblies Accessibility -TypeDefinition @"
using System; using System.Text; using System.Runtime.InteropServices; using Accessibility;
public static class A11y {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern IntPtr FindWindowW(string c, string t);
  [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("oleacc.dll")] static extern int AccessibleObjectFromWindow(IntPtr h, int id, ref Guid iid, [MarshalAs(UnmanagedType.IUnknown)] out object o);
  [DllImport("oleacc.dll", CharSet=CharSet.Unicode)] static extern uint GetRoleTextW(uint role, StringBuilder sb, uint n);
  public static string Dump(int[] keys) {
    IntPtr h = FindWindowW("FluxOMTMain", null);
    if (h == IntPtr.Zero) return "main window not found";
    foreach (int k in keys) { PostMessageW(h, 0x0100, (IntPtr)k, IntPtr.Zero); System.Threading.Thread.Sleep(150); }
    System.Threading.Thread.Sleep(300);
    Guid iid = new Guid("618736E0-3C3D-11CF-810C-00AA00389B71");
    object o;
    int hr = AccessibleObjectFromWindow(h, -4, ref iid, out o);
    if (hr != 0) return "AccessibleObjectFromWindow failed " + hr;
    IAccessible acc = (IAccessible)o;
    var sb = new StringBuilder();
    object focus = null; try { focus = acc.accFocus; } catch {}
    sb.AppendLine("window: " + acc.get_accName(0) + "   children: " + acc.accChildCount + "   focus: " + (focus ?? "-"));
    for (int i = 1; i <= acc.accChildCount; i++) {
      object role = acc.get_accRole(i); var rt = new StringBuilder(64); GetRoleTextW((uint)(int)role, rt, 64);
      string val = ""; try { val = acc.get_accValue(i); } catch {}
      int state = (int)acc.get_accState(i);
      string marks = ((state & 0x4) != 0 ? " [focus]" : "") + ((state & 0x10) != 0 ? " [coché]" : "") + ((state & 0x1) != 0 ? " [inactif]" : "");
      sb.AppendLine(String.Format("{0,3} {1,-20} {2,-46} {3}{4}", i, rt.ToString(), acc.get_accName(i), val, marks));
    }
    return sb.ToString();
  }
}
"@
[A11y]::Dump($Keys)
