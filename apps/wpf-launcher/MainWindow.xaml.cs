using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Shell;
using System.Windows.Threading;
using Microsoft.Win32;

namespace CheekyRender.WpfLauncher {
    public partial class MainWindow : Window {
        private NativeBridge backend;
        private readonly IniSettings ini = new IniSettings();
        private readonly Dictionary<string,FrameworkElement> editors = new Dictionary<string,FrameworkElement>();
        private DispatcherTimer ticker;
        private bool filling;
        private bool resolutionDirty;
        private bool fetchPending;
        private Expander fgSection;
        private TextBlock outputNotice;
        private readonly Dictionary<string,Window> dialogs = new Dictionary<string,Window>();
        private readonly Dictionary<string,FrameworkElement> rows = new Dictionary<string,FrameworkElement>();
        private Button afwOptions;
        private Button fetchResolution;
        private TextBlock resolutionReadout;
        private double referenceWidth,referenceHeight;
        private readonly Brush secondary = (Brush)new BrushConverter().ConvertFromString("#A7B7C8");
        private readonly Brush panel = (Brush)new BrushConverter().ConvertFromString("#1B222C");
        private readonly Brush border = (Brush)new BrushConverter().ConvertFromString("#334252");
        private readonly Brush accent = (Brush)new BrushConverter().ConvertFromString("#57B5EB");

        public MainWindow() {
            InitializeComponent();
            WindowChrome.SetWindowChrome(this, new WindowChrome {
                CaptionHeight=40, ResizeBorderThickness=new Thickness(6),
                CornerRadius=new CornerRadius(0), GlassFrameThickness=new Thickness(0),
                UseAeroCaptionButtons=false
            });
            ContentRendered += (s,e) => Initialize();
            Closing += (s,e) => {
                foreach(var dialog in dialogs.Values.ToArray())dialog.Close();
                if(ticker!=null)ticker.Stop();
                if(backend!=null)backend.Dispose();
            };
        }
        private void Initialize() {
            try {
                InstallBundledProfiles();
                backend=new NativeBridge(new System.Windows.Interop.WindowInteropHelper(this).Handle);
                BuildSections();
                RefreshSettings();
                BackendLabel.Text="";
                ticker=new DispatcherTimer { Interval=TimeSpan.FromMilliseconds(700) };
                ticker.Tick+=(s,e)=>PollStatus();
                ticker.Start();
                PollStatus();
            } catch(Exception ex) {
                StartButton.IsEnabled=false;
                BackendLabel.Text="Unable to start the controller.";
                StatusText.Text=ex.Message;
                MessageBox.Show(this,ex.Message,"CheekyRender WPF launcher",MessageBoxButton.OK,MessageBoxImage.Error);
            }
        }
        private static void InstallBundledProfiles() {
            var source=Path.Combine(AppDomain.CurrentDomain.BaseDirectory,"profiles","3.461.691.0");
            var destination=Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),"CheekyRender");
            foreach(var name in new[]{"fh6-discovered-profile.ini","fh6-history-profile.ini"}) {
                var bundled=Path.Combine(source,name);
                var installed=Path.Combine(destination,name);
                if(!File.Exists(bundled)||File.Exists(installed))continue;
                Directory.CreateDirectory(destination);
                File.Copy(bundled,installed,false);
            }
        }
        private static ComboBoxItem Item(string name,string value) => new ComboBoxItem {Content=name,Tag=value};
        private static ComboBoxItem[] Options(string key) {
            switch (key) {
                case "mode": return new[] {
                    Item("Mono","mono"), Item("Full-rate AFR","afr"),
                    Item("AFR-half","afr-half"), Item("AFW (PureDark)","afw"),
                    Item("Full-rate AFR v2","afr-v2"), Item("Half-rate AFR v2","afr-half-v2"),
                    Item("AFR v3 DLSS-FG","afr-dlss-fg")};
                case "dlssFgMultiplier": return new[] {Item("2x (standard)","2"),Item("4x (multi-frame)","4")};
                case "vrsMode": return new[] {Item("Off","off"),Item("Foveated / VRS Tier 2","tier2-foveated")};
                case "dlssSrPreset": return new[] {Item("Use game preset","0"),Item("Preset K (quality)","1"),
                    Item("Preset L (stable/sharp)","2"),Item("Preset M (performance)","3")};
                case "dlssFgResolutionPercent":
                case "dlssFgPeripheralPercent": return new[] {Item("25%","25"),Item("50%","50"),Item("75%","75"),Item("100% native","100")};
                case "dlssFgPeripheralMethod": return new[] {Item("None (previous same-eye frame)","0"),Item("Simple motion-vector warping","1"),Item("Bidirectional interpolation","2"),Item("DLSS","3")};
                case "dlssNrPreset": return new[] {Item("Default","0"),Item("Preset 1","1")};
                case "afwHistoryCutoffMetres":
                case "afwMovingHistoryCutoffMetres": return new[] {Item("0.5 metres","0.5"),Item("1 metre","1"),Item("2 metres","2"),Item("5 metres","5"),Item("10 metres","10"),Item("No cutoff","0")};
                case "afwHistoricalDepthVisibilityTolerance": return Enumerable.Range(0,7).Select(i=>Item(
                    (i==0?"Original":(1<<i)+"x")+" ("+(0.003*(1<<i)).ToString("0.###",CultureInfo.InvariantCulture)+")",
                    (0.003*(1<<i)).ToString(CultureInfo.InvariantCulture))).ToArray();
                case "afwMovingDetectionLevel": case "afwMotionMatchLevel":
                case "afwPositionAmbiguityLevel": case "afwDepthAmbiguityLevel":
                case "afwPackedDepthMotionLevel": case "afwDllMotionIgnoreLevel":
                    return Enumerable.Range(0,7).Select(i=>Item(i==0?"Original":(1<<i)+"x",i.ToString())).ToArray();
                case "dlssNrDepthConvention": return new[] {Item("Game NGX flags","game"),Item("Normal","normal"),Item("Reversed","reversed")};
                default: throw new InvalidOperationException("Unknown choice: "+key);
            }
        }
        private Button ActionButton(string title, Action action) {
            var button=new Button {Content=title, Margin=new Thickness(0,4,6,0)};
            button.Click+=(s,e)=>action();
            return button;
        }
        private StackPanel GroupPanel(string group) {
            var section=new StackPanel {Margin=new Thickness(14,5,14,12)};
            var specs=SettingSchema.All.Where(x=>x.Group==group).ToArray();
            Action<SettingSpec,Panel> add=(spec,parent)=>{
                var row=BuildSettingRow(spec);rows[spec.Key]=row;parent.Children.Add(row);
            };
            var handled=new HashSet<string>();
            Action<Panel,string[]> shared=(parent,keys)=>{
                foreach(var key in keys) {var spec=specs.First(x=>x.Key==key);add(spec,parent);handled.Add(key);}
            };
            if(group=="Rendering") {
                var top=new Grid();
                top.ColumnDefinitions.Add(new ColumnDefinition {Width=new GridLength(2,GridUnitType.Star)});
                top.ColumnDefinitions.Add(new ColumnDefinition {Width=new GridLength(1,GridUnitType.Star)});
                top.ColumnDefinitions.Add(new ColumnDefinition {Width=new GridLength(1,GridUnitType.Star)});
                int column=0;
                foreach(var key in new[]{"mode","renderWidth","renderHeight"}) {
                    var spec=specs.First(x=>x.Key==key);var row=BuildSettingRow(spec);
                    rows[key]=row;handled.Add(key);Grid.SetColumn(row,column++);top.Children.Add(row);
                }
                top.ColumnDefinitions.Add(new ColumnDefinition {Width=GridLength.Auto});
                fetchResolution=ActionButton("Fetch",()=>Probe_Click(this,null));
                fetchResolution.ToolTip="Fetch the headset render resolution and replace Width and Height.";
                Grid.SetColumn(fetchResolution,3);top.Children.Add(fetchResolution);
                section.Children.Add(top);
                shared(section,new[]{"dlssFgMultiplier"});
            }
            if(group=="Foveated rendering") {
                var top=new UniformGrid {Columns=2};
                shared(top,new[]{"vrsMode"});section.Children.Add(top);
            }
            if(group=="Foveated DLSS-SR") {
                var top=new UniformGrid {Columns=3};
                shared(top,new[]{"foveatedDlss","dlssSrPreset","dlssSrFixMotionBlur"});section.Children.Add(top);
                handled.Add("dlssSrPeripheralDlaa");
            }
            if(group=="Foveated DLSS-FG") {
                var top=new StackPanel();
                shared(top,new[]{"dlssFgResolutionPercent","dlssFgSharpCenter"});
                handled.Add("dlssFgPeripheralPercent");handled.Add("dlssFgPeripheralMethod");
                section.Children.Add(top);
            }
            if(group=="View camera") {
                Action<string,string[]> category=(title,keys)=> {
                    section.Children.Add(new TextBlock {Text=title,FontWeight=FontWeights.SemiBold,Margin=new Thickness(0,8,0,4)});
                    shared(section,keys);
                };
                category("View",new[]{"fovOffset","worldScale","chaseFovOffset"});
                category("Cockpit motion",new[]{"cockpitRoadBounce","cockpitBodyMotion","cockpitImpactMotion"});
                category("Stereo",new[]{"afrIpdOffset","afrConvergence"});
                category("Seat position (Shift+Alt+WASD / QE)",new[]{"seatX","seatY","seatZ"});
                return section;
            }
            var toggles=new WrapPanel();
            foreach(var spec in specs.Where(x=>x.Type==Kind.Bool && !handled.Contains(x.Key)))add(spec,toggles);
            if(group=="DLSS neural rendering")shared(toggles,new[]{"dlssNrPreset"});
            if(toggles.Children.Count>0)section.Children.Add(toggles);
            foreach(var spec in specs.Where(x=>x.Type!=Kind.Bool && x.Type!=Kind.Slider && !handled.Contains(x.Key)))add(spec,section);
            var sliders=new UniformGrid {Columns=1};
            foreach(var spec in specs.Where(x=>x.Type==Kind.Slider && !handled.Contains(x.Key))) {
                if(group=="Foveated DLSS-SR" && spec.Key=="dlssSrPeripheralDlaaScale") {
                    if(sliders.Children.Count>0)section.Children.Add(sliders);
                    add(specs.First(x=>x.Key=="dlssSrPeripheralDlaa"),section);
                    sliders=new UniformGrid {Columns=1};
                }
                add(spec,sliders);
            }
            if(sliders.Children.Count>0)section.Children.Add(sliders);
            if(group=="Foveated DLSS-FG") {
                var bottom=new UniformGrid {Columns=2};
                shared(bottom,new[]{"dlssFgPeripheralPercent","dlssFgPeripheralMethod"});section.Children.Add(bottom);
            }
            if(group=="Foveated rendering")section.Children.Add(new TextBlock {
                Text="Middle offset adds to center width and height. 0% removes the middle-detail band.",
                TextWrapping=TextWrapping.Wrap,Foreground=secondary,FontSize=11,Margin=new Thickness(0,4,0,0)});
            if(group=="Color tuning")section.Children.Add(ActionButton("Reset Color",()=> {
                NativeAction(16);ScheduleRefresh();
            }));
            if(group=="Foveated output") {
                outputNotice=new TextBlock {Text="Set to values of DLSS-FG when DLSS-FG enabled.",
                    Foreground=secondary,Margin=new Thickness(0,0,0,8),Visibility=Visibility.Collapsed};
                section.Children.Insert(0,outputNotice);
            }
            return section;
        }
        private void BuildSections() {
            SectionsHost.Children.Clear(); editors.Clear(); rows.Clear();
            GamePathHost.Children.Add(GroupPanel("Game & session"));
            foreach (var group in new[]{"Rendering","Foveated rendering","Foveated DLSS-SR",
                "Foveated DLSS-FG","Foveated output","DLSS neural rendering","Vehicle LOD","View camera","HUD","Flat screen","Color tuning"}) {
                var expander=new Expander {IsExpanded=group=="Rendering",Margin=new Thickness(0,0,0,7),
                    BorderThickness=new Thickness(1),BorderBrush=border,Background=panel,
                    Header=new TextBlock {Text=group=="Color tuning"?"Color grading":group,Margin=new Thickness(10,6,10,6),FontWeight=FontWeights.SemiBold}};
                if(group=="Foveated DLSS-FG")fgSection=expander;
                var section=GroupPanel(group);
                if(group=="Rendering") {
                    afwOptions=ActionButton("AFW history options…",()=>ShowSettingsDialog("AFW history"));
                    section.Children.Add(afwOptions);
                }
                expander.Content=section; SectionsHost.Children.Add(expander);
            }
            var tools=new WrapPanel {Margin=new Thickness(0,4,0,12)};
            foreach(var spec in SettingSchema.All.Where(x=>x.Group=="Diagnostics")) {
                var row=BuildSettingRow(spec);rows[spec.Key]=row;tools.Children.Add(row);
            }
            SectionsHost.Children.Add(tools);
        }
        private void ShowSettingsDialog(string group) {
            Window existing;
            if(dialogs.TryGetValue(group,out existing)) {existing.Activate();return;}
            var dialog=new Window {Title=group,Owner=this,Width=780,Height=720,MinWidth=650,MinHeight=400,
                Background=Background,Foreground=Foreground,FontFamily=FontFamily,FontSize=13,
                WindowStartupLocation=WindowStartupLocation.CenterOwner};
            var root=new DockPanel {Margin=new Thickness(16)};
            var buttons=new WrapPanel {Margin=new Thickness(0,8,0,0)};
            if(group=="Color tuning")
                buttons.Children.Add(ActionButton("Reset color grading",()=> {
                    NativeAction(16);ScheduleRefresh();
                }));
            buttons.Children.Add(ActionButton("Close",()=>dialog.Close()));
            DockPanel.SetDock(buttons,Dock.Bottom);root.Children.Add(buttons);
            var content=GroupPanel(group);
            root.Children.Add(new ScrollViewer {Content=content,VerticalScrollBarVisibility=ScrollBarVisibility.Auto,
                HorizontalScrollBarVisibility=ScrollBarVisibility.Disabled});
            dialog.Content=root;dialogs[group]=dialog;
            dialog.Closed+=(s,e)=> {
                dialogs.Remove(group);
                foreach(var spec in SettingSchema.All.Where(x=>x.Group==group)) {editors.Remove(spec.Key);rows.Remove(spec.Key);}
            };
            RefreshSettings();dialog.Show();
        }
        private FrameworkElement BuildSettingRow(SettingSpec spec) {
            var isLocked=spec.Key=="configVersion" || spec.Key=="renderReferenceWidth" || spec.Key=="renderReferenceHeight";
            if(spec.Type==Kind.Bool) {
                var check = new CheckBox { Margin=new Thickness(0,5,16,5),Content=spec.Title,ToolTip=spec.Title, IsEnabled=!isLocked };
                check.Checked+=(s,e)=>Commit(spec.Key,"1");
                check.Unchecked+=(s,e)=>Commit(spec.Key,"0");
                editors[spec.Key]=check;
                return check;
            }
            var outer=new Grid {Margin=new Thickness(0,4,8,4)};
            if(spec.Key.EndsWith("HeightOffset"))outer.ToolTip="Positive moves up; negative moves down. -1 = bottom, 0 = center, +1 = top. The whole region stays inside the frame.";
            var shortLabel=spec.Key=="dlssSrPreset"||spec.Key=="dlssNrPreset"||spec.Key=="mode"||spec.Key=="renderWidth"||spec.Key=="renderHeight";
            outer.ColumnDefinitions.Add(new ColumnDefinition {Width=shortLabel?GridLength.Auto:new GridLength(spec.Key=="dlssSrPeripheralDlaaScale"?180:150)});
            outer.ColumnDefinitions.Add(new ColumnDefinition{Width=new GridLength(1,GridUnitType.Star)});
            var label=new TextBlock {TextWrapping=shortLabel?TextWrapping.NoWrap:TextWrapping.Wrap, Margin=new Thickness(0,0,12,0),Text=spec.Key=="renderWidth"?"Width":spec.Key=="renderHeight"?"Height":spec.Key=="mode"?"VR mode":spec.Title,Foreground=secondary,ToolTip=spec.Title,VerticalAlignment=VerticalAlignment.Center};
            outer.Children.Add(label);
            if(spec.Type==Kind.Option) {
                var combo=new ComboBox {MinWidth=spec.Key=="dlssSrPreset"?140:150,HorizontalAlignment=HorizontalAlignment.Stretch};
                foreach(var choice in Options(spec.Key))combo.Items.Add(choice);
                combo.SelectionChanged+=(s,e)=> {
                    var current=combo.SelectedItem as ComboBoxItem;
                    if(current!=null)Commit(spec.Key,(string)current.Tag);
                };
                editors[spec.Key]=combo;
                Grid.SetColumn(combo,1);outer.Children.Add(combo);
                return outer;
            }
            if(spec.Key=="vrsMiddleOffset") {
                label.ToolTip="Adds the same percentage points to center width and height. Example: 10% changes 0.60 x 0.45 to 0.70 x 0.55. Zero skips the middle band.";
                outer.ToolTip=label.ToolTip;
            }
            if(spec.Key=="afrConvergence")outer.ToolTip="Adjusts stereo projection alignment (perceived depth). IPD adjusts eye separation.";
            if(spec.Key=="cockpitRoadBounce")outer.ToolTip="Scales vertical and off-road cockpit bounce. 0% disables those camera layers. Supported on FH6 3.498.592.0.";
            if(spec.Key=="cockpitBodyMotion")outer.ToolTip="Scales cockpit lean and sway from acceleration, drift, suspension, speed and wind. Supported on FH6 3.498.592.0.";
            if(spec.Key=="cockpitImpactMotion")outer.ToolTip="Scales cockpit jolts from landings and collisions. Supported on FH6 3.498.592.0.";
            if(spec.Type==Kind.Slider) {
                var row=new Grid();
                row.ColumnDefinitions.Add(new ColumnDefinition{Width=new GridLength(1,GridUnitType.Star)});
                row.ColumnDefinitions.Add(new ColumnDefinition{Width=new GridLength(spec.Key=="renderResolutionScale"?185:44)});
                var slider=new Slider {Minimum=spec.Min,Maximum=spec.Max,SmallChange=spec.Step,
                    LargeChange=spec.Step*5,TickFrequency=spec.Step, IsSnapToTickEnabled=true,
                    Margin=new Thickness(0,0,8,0),Tag=spec.Key};
                var value = new TextBlock {TextAlignment=TextAlignment.Right,VerticalAlignment=VerticalAlignment.Center,Foreground=secondary};
                if(spec.Key=="renderResolutionScale")resolutionReadout=value;
                Action updateReadout=()=>value.Text=spec.Key=="vrsMiddleOffset" || spec.Key=="dlssSrPeripheralDlaaScale" ||
                    spec.Key.StartsWith("cockpit",StringComparison.Ordinal)
                    ? (slider.Value*100).ToString("0",CultureInfo.InvariantCulture)+"%"
                    : slider.Value.ToString(spec.Step>=1?"0":spec.Step<0.01?"0.000":"0.00",CultureInfo.InvariantCulture);
                slider.ValueChanged+=(s,e)=>updateReadout();
                updateReadout();
                if(spec.Key=="renderResolutionScale")slider.ValueChanged+=(s,e)=>UpdateRenderScaleReadout(slider.Value,true);
                // Commit on release; do not trigger expensive DLSS/FG resource
                // recreation for every intermediate drag sample.
                slider.AddHandler(Thumb.DragCompletedEvent,new DragCompletedEventHandler((s,e)=>Commit(spec.Key,slider.Value.ToString("0.######",CultureInfo.InvariantCulture))));
                slider.PreviewMouseLeftButtonUp+=(s,e)=>Commit(spec.Key,slider.Value.ToString("0.######",CultureInfo.InvariantCulture));
                slider.KeyUp+=(s,e)=>Commit(spec.Key,slider.Value.ToString("0.######",CultureInfo.InvariantCulture));
                row.Children.Add(slider);Grid.SetColumn(value,1);row.Children.Add(value);
                editors[spec.Key]=slider;
                Grid.SetColumn(row,1);outer.Children.Add(row);
                return outer;
            }
            var text=new TextBox {MinWidth=spec.Key=="renderWidth"||spec.Key=="renderHeight"?65:150,IsEnabled=!isLocked,ToolTip=spec.Title};
            if(spec.Key=="renderWidth" || spec.Key=="renderHeight")
                text.TextChanged+=(s,e)=>{if(!filling) {resolutionDirty=true;UpdateRenderScaleReadout(((Slider)editors["renderResolutionScale"]).Value);}};
            text.LostKeyboardFocus+=(s,e)=>ValidateAndCommit(spec,text);
            text.KeyDown+=(s,e)=> {
                if(e.Key==Key.Enter) {
                    ValidateAndCommit(spec,text);
                    Keyboard.ClearFocus();e.Handled=true;
                }
            };
            editors[spec.Key]=text;
            if(spec.Key=="gamePath" || spec.Key=="afwRuntimePath") {
                var picker=new DockPanel();
                var choose=new Button { Content="Browse…",Padding=new Thickness(10,5,10,5),Margin=new Thickness(9,0,0,0)};
                DockPanel.SetDock(choose,Dock.Right);picker.Children.Add(choose);
                choose.Click+=(s,e)=> {
                    var fileDialog=new OpenFileDialog {Filter=spec.Key=="gamePath"?
                        "FH6 executable (*.exe)|*.exe|All files|*.*":"Windows DLL (*.dll)|*.dll|All files|*.*"};
                    if(fileDialog.ShowDialog(this)==true){text.Text=fileDialog.FileName;ValidateAndCommit(spec,text);}
                };
                picker.Children.Add(text);
                Grid.SetColumn(picker,1);outer.Children.Add(picker);
            } else { Grid.SetColumn(text,1);outer.Children.Add(text); }
            return outer;
        }
        private void ValidateAndCommit(SettingSpec spec,TextBox edit) {
            if(filling || !edit.IsEnabled)return;
            var value=edit.Text.Trim();
            if(spec.Type==Kind.Number) {
                double number;
                if (!double.TryParse(value,NumberStyles.Float,CultureInfo.InvariantCulture,out number)
                    || double.IsInfinity(number) || double.IsNaN(number) ||
                    ((spec.Key.EndsWith("Level",StringComparison.Ordinal)||spec.Key.Contains("Capacity") ||
                      spec.Key.EndsWith("Percent",StringComparison.Ordinal)||spec.Key=="dlssNrPreset" ||
                      spec.Key=="renderWidth"||spec.Key=="renderHeight") && (number<0 || number!=Math.Truncate(number)))) {
                    edit.BorderBrush=Brushes.IndianRed;
                    BackendLabel.Text="Enter a valid number for "+spec.Title+".";
                    return;
                }
                edit.BorderBrush=border;
            }
            if(spec.Key=="renderWidth" || spec.Key=="renderHeight") {
                uint width,height;
                var widthText=((TextBox)editors["renderWidth"]).Text.Trim();
                var heightText=((TextBox)editors["renderHeight"]).Text.Trim();
                if(!uint.TryParse(widthText,out width) || !uint.TryParse(heightText,out height) ||
                    (width==0)!=(height==0)) {
                    BackendLabel.Text="Enter both resolution dimensions, or use 0 x 0 for automatic.";
                    return;
                }
                try {
                    backend.SetSetting("renderWidth",width+"\nrenderHeight="+height);
                    resolutionDirty=false;BackendLabel.Text="";RefreshSettings();
                } catch(Exception ex) {BackendLabel.Text=ex.Message;}
                return;
            }
            Commit(spec.Key,value);
        }
        private void Commit(string key,string value) {
            if(filling || backend==null || !backend.Active)return;
            try {
                var current=ini.Read();
                string previous;
                if(current.TryGetValue(key,out previous) && SameValue(previous,value))return;
                if(key=="renderResolutionScale" && referenceWidth>0 && referenceHeight>0) {
                    double scale=double.Parse(value,CultureInfo.InvariantCulture);
                    var width=(uint)Math.Round(referenceWidth*scale,MidpointRounding.AwayFromZero);
                    var height=(uint)Math.Round(referenceHeight*scale,MidpointRounding.AwayFromZero);
                    backend.SetSetting(key,value+"\nrenderWidth="+width+"\nrenderHeight="+height);
                    resolutionDirty=false;
                } else backend.SetSetting(key,value);
                BackendLabel.Text="";
                RefreshSettings();
            } catch(Exception ex) {
                BackendLabel.Text="Could not save "+SettingSchema.All.First(x=>x.Key==key).Title+".";
                MessageBox.Show(this,ex.Message,"Settings error",MessageBoxButton.OK,MessageBoxImage.Warning);
            }
        }
        private void RefreshSettings() {
            if(filling || editors.Count==0)return;
            Dictionary<string,string> values;
            try {values=ini.Read();} catch(IOException) {return;}
            if(values.Count==0)return;
            string reference;
            if(values.TryGetValue("renderReferenceWidth",out reference))double.TryParse(reference,NumberStyles.Float,CultureInfo.InvariantCulture,out referenceWidth);
            if(values.TryGetValue("renderReferenceHeight",out reference))double.TryParse(reference,NumberStyles.Float,CultureInfo.InvariantCulture,out referenceHeight);
            filling=true;
            try {
                foreach(var spec in SettingSchema.All) {
                    FrameworkElement control;
                    string value;
                    if(!editors.TryGetValue(spec.Key,out control) || !values.TryGetValue(spec.Key,out value))continue;
                    if(resolutionDirty && (spec.Key=="renderWidth"||spec.Key=="renderHeight"))continue;
                    if(control.IsMouseCaptureWithin || control.IsKeyboardFocusWithin)continue;
                    if(control is CheckBox) ((CheckBox)control).IsChecked=value=="1" || value=="true" || value=="on";
                    else if(control is TextBox) {
                        var box=(TextBox)control;
                        if(!box.IsKeyboardFocusWithin)box.Text=value;
                    } else if(control is ComboBox) {
                        var combo=(ComboBox)control;
                        foreach(ComboBoxItem choice in combo.Items) {
                            if(SameValue((string)choice.Tag,value)){combo.SelectedItem=choice;break;}
                        }
                    } else if(control is Slider) {
                        double parsed;
                        if(double.TryParse(value,NumberStyles.Float,CultureInfo.InvariantCulture,out parsed))
                            ((Slider)control).Value=Math.Min(spec.Max,Math.Max(spec.Min,parsed));
                    }
                }
                UpdateDependencies(values);
                UpdateRenderScaleReadout(((Slider)editors["renderResolutionScale"]).Value);
            } finally {filling=false;}
        }
        private void UpdateRenderScaleReadout(double scale,bool preview=false) {
            if(resolutionReadout==null)return;
            var prefix=scale.ToString("0.00",CultureInfo.InvariantCulture)+"x -> ";
            uint width=0,height=0;
            FrameworkElement widthEditor,heightEditor;
            if(!preview && editors.TryGetValue("renderWidth",out widthEditor) && editors.TryGetValue("renderHeight",out heightEditor)) {
                uint.TryParse(((TextBox)widthEditor).Text,out width);
                uint.TryParse(((TextBox)heightEditor).Text,out height);
            }
            resolutionReadout.Text=width>0 && height>0 ? prefix+width+"x"+height :
                referenceWidth>0 && referenceHeight>0
                ? prefix+Math.Round(referenceWidth*scale,MidpointRounding.AwayFromZero)+"x"+Math.Round(referenceHeight*scale,MidpointRounding.AwayFromZero)
                : prefix+"click Fetch";
        }
        private static bool SameValue(string left,string right) {
            double a,b;
            return string.Equals(left,right,StringComparison.OrdinalIgnoreCase) ||
                (double.TryParse(left,NumberStyles.Float,CultureInfo.InvariantCulture,out a) &&
                 double.TryParse(right,NumberStyles.Float,CultureInfo.InvariantCulture,out b) && Math.Abs(a-b)<0.0000001);
        }
        private void UpdateDependencies(Dictionary<string,string> values) {
            Func<string,bool> on=key=>values.ContainsKey(key) && (values[key]=="1"||values[key]=="true");
            Action<string,bool> enable=(key,enabled)=>{FrameworkElement row;if(rows.TryGetValue(key,out row))row.IsEnabled=enabled;};
            string currentMode;
            bool showMfg = values.TryGetValue("mode",out currentMode) && currentMode=="afr-dlss-fg";
            enable("dlssFgMultiplier",showMfg);
            FrameworkElement mfgRow;
            if(rows.TryGetValue("dlssFgMultiplier",out mfgRow))
                mfgRow.Visibility=showMfg?Visibility.Visible:Visibility.Collapsed;
            string multiplier;
            bool mfg4=showMfg && values.TryGetValue("dlssFgMultiplier",out multiplier) && multiplier=="4";
            FrameworkElement transportRow;
            if(rows.TryGetValue("transportTripleBuffering",out transportRow))
                transportRow.Visibility=mfg4?Visibility.Collapsed:Visibility.Visible;
            var match=on("dlssSrMatchFoveated");
            foreach(var key in new[]{"dlssSrUpscaleWidth","dlssSrUpscaleHeight","dlssSrHeightOffset","vrsRoundness"})enable(key,!match);
            foreach(var key in new[]{"dlssSrUpscaleWidth","dlssSrUpscaleHeight"})((Slider)editors[key]).Minimum=match?0.05:0.2;
            if(match) {
                foreach(var pair in new[]{new[]{"dlssSrUpscaleWidth","vrsCenterWidth"},new[]{"dlssSrUpscaleHeight","vrsCenterHeight"},new[]{"dlssSrHeightOffset","vrsHeightOffset"}}) {
                    FrameworkElement editor;string raw;double number;
                    if(editors.TryGetValue(pair[0],out editor) && values.TryGetValue(pair[1],out raw) &&
                        double.TryParse(raw,NumberStyles.Float,CultureInfo.InvariantCulture,out number))((Slider)editor).Value=number;
                }
                ((Slider)editors["vrsRoundness"]).Value=0;
            }
            string vrsMode;
            foreach(var key in new[]{"vrsCenterWidth","vrsCenterHeight","vrsHeightOffset","vrsRoundness","vrsMiddleOffset"}) {
                FrameworkElement row;if(rows.TryGetValue(key,out row))row.Visibility=
                    values.TryGetValue("vrsMode",out vrsMode)&&vrsMode=="tier2-foveated"?Visibility.Visible:Visibility.Collapsed;
            }
            foreach(var key in new[]{"dlssFgPeripheralPercent","dlssFgPeripheralMethod","dlssFgCenterWidth","dlssFgCenterHeight","dlssFgHeightOffset","dlssFgTransitionWidth"})enable(key,on("dlssFgSharpCenter"));
            enable("carLodDistanceScale",on("carLodEnabled"));
            enable("carLodAllowHighestNonFocus",on("carLodEnabled"));
            enable("carLodHighDetailCapacity",on("carLodEnabled"));
            string mode;var afw=values.TryGetValue("mode",out mode)&&mode=="afw";
            if(afwOptions!=null)afwOptions.Visibility=afw?Visibility.Visible:Visibility.Collapsed;
            var automatic=mode=="afr-dlss-fg";
            if(fgSection!=null)fgSection.Visibility=automatic?Visibility.Visible:Visibility.Collapsed;
            if(outputNotice!=null)outputNotice.Visibility=automatic?Visibility.Visible:Visibility.Collapsed;
            foreach(var key in new[]{"foveatedOutput","outputFocusWidth","outputFocusHeight","outputHeightOffset","outputPeripheralScale"})enable(key,!automatic);
            var traffic=on("afwMovingHistory")&&on("afwNearHistoryCompensation");
            foreach(var key in new[]{"afwHistoryCutoffMetres","afwMovingDetectionLevel","afwMotionMatchLevel",
                "afwPositionAmbiguityLevel","afwDepthAmbiguityLevel","afwPackedDepthMotionLevel"})enable(key,traffic);
            enable("afwMovingHistoryCutoffMetres",on("afwMovingHistory"));
        }
        private static readonly string[] AddressLocationNames = {
            "Camera publication function", "Camera application function",
            "Presentation render function", "Jitter sampler function",
            "Presentation setup function", "PostRender function",
            "Camera assignment function", "Geometry reader", "Temporal advance",
            "Geometry writer", "Jitter producer call", "Jitter result store",
            "Live temporal sampler", "Camera publication hook slot",
            "Camera application hook slot 1", "Camera application hook slot 2",
            "Camera application hook slot 3", "Presentation render hook slot",
            "Presentation setup hook slot", "PostRender hook slot"
        };
        // Order matches binding_references in native_shadow_capture.cpp.
        private static readonly string[] ShadowLocationNames={
            "Main lighting binding slot", "Forward+ lighting binding slot", "Common lighting bindings",
            "Main lighting binding method", "Forward+ lighting binding method", "Common binding method",
            "Descriptor strides", "Descriptor heap starts", "Descriptor allocation", "Descriptor release",
            "Descriptor table cache", "Texture view class", "Texture registry"
        };
        private void UpdateAddressStatus(ulong report) {
            const ulong mask=0xFFFFF;
            var checkedLocations=(report>>20)&mask;
            var found=(report&mask)&checkedLocations;
            var missing=(report>>40)&7;
            var profile=(int)((report>>43)&15);
            var fresh=(report&(1UL<<47))!=0;
            var restartRequired=(report&(1UL<<48))!=0;
            var shadowState=(int)((report>>49)&3);
            var shadowFound=(report>>51)&0x1FFF;
            var shadowCount=Enumerable.Range(0,ShadowLocationNames.Length).Count(i=>(shadowFound&(1UL<<i))!=0);
            if(!fresh) {
                AddressStatusButton.Content="○";AddressStatusButton.Foreground=secondary;
                AddressStatusSummary.Text="Waiting for address discovery";
                AddressCounts.Text="No current game discovery report.";
                AddressDetails.Text="Start FH6 to see the live found, unresolved and not-yet-checked locations. Previous session results expire automatically.";
                return;
            }
            var foundCount=Enumerable.Range(0,20).Count(i=>(found&(1UL<<i))!=0);
            var checkedCount=Enumerable.Range(0,20).Count(i=>(checkedLocations&(1UL<<i))!=0);
            var unresolved=checkedCount-foundCount;
            AddressCounts.Text=string.Format("View/temporal locations: {0}/20 found · {1} unresolved · {2} not checked",
                foundCount,unresolved,20-checkedCount)+Environment.NewLine+
                string.Format("Shadow/lighting locations: {0}/{1} found",shadowCount,ShadowLocationNames.Length);
            var profileReady=profile==1||profile==2;
            var profileText=profile==1?"Ready (built-in profile)":profile==2?"Ready (saved profile)":
                profile==7?"Setup complete; restart FH6":profile==8?"Failed":
                profile>=3&&profile<=6?"Setup in progress":"Unavailable";
            var lines=new List<string> {
                "Required camera profile: "+profileText,
                "View/temporal hooks: "+((missing&1)==0?"Active":"Unavailable"),
                "Object/bone history: "+((missing&2)==0?"Available":"Unavailable"),
                "Packed motion: "+((missing&4)==0?"Available":"Unavailable"),
                "Per-eye shadows/lighting: "+(shadowState==2?"Active":shadowState==1?"Searching":
                    shadowState==3?"Unavailable":"Not started"),
                restartRequired?"New history profile saved: restart FH6":"", "View/temporal discovery locations:"
            };
            for(int i=0;i<AddressLocationNames.Length;i++) {
                var bit=1UL<<i;
                var result=(checkedLocations&bit)==0?"Not checked":(found&bit)!=0?"Found":"Unresolved";
                lines.Add(result+" — "+AddressLocationNames[i]);
            }
            lines.Add("");
            lines.Add("Shadow/lighting discovery locations:");
            for(int i=0;i<ShadowLocationNames.Length;i++)
                lines.Add(((shadowFound&(1UL<<i))!=0?"Found":shadowState==3?"Unresolved":"Not found yet")+" — "+ShadowLocationNames[i]);
            lines.Add("");
            lines.Add("Unresolved means missing, ambiguous, or failed validation. Not checked means discovery stopped before that check. Hooks activate only when all required checks pass.");
            lines.Add("Object/bone history and packed motion report availability only.");
            var details=string.Join(Environment.NewLine,lines);
            if(AddressDetails.Text!=details) {
                var offset=AddressDetails.VerticalOffset;
                AddressDetails.Text=details;AddressDetails.ScrollToVerticalOffset(offset);
            }
            if(profile==8||profile==0) {
                AddressStatusButton.Content="✕";AddressStatusButton.Foreground=Brushes.IndianRed;
                AddressStatusSummary.Text="Required camera locations unavailable";
            } else if(!profileReady) {
                AddressStatusButton.Content="○";AddressStatusButton.Foreground=secondary;
                AddressStatusSummary.Text="Camera setup in progress";
            } else if(restartRequired) {
                AddressStatusButton.Content="⚠";AddressStatusButton.Foreground=Brushes.Goldenrod;
                AddressStatusSummary.Text="Addresses saved — restart FH6";
            } else if(missing!=0) {
                AddressStatusButton.Content="⚠";AddressStatusButton.Foreground=Brushes.Goldenrod;
                AddressStatusSummary.Text=(missing&1)!=0?"History locations unavailable: V2/V3/AFW":"History locations unavailable: AFW";
            } else if(shadowState==3) {
                AddressStatusButton.Content="⚠";AddressStatusButton.Foreground=Brushes.Goldenrod;
                AddressStatusSummary.Text="Shadow locations unavailable";
            } else if(found==mask && shadowState!=1) {
                AddressStatusButton.Content="✓";AddressStatusButton.Foreground=Brushes.MediumSeaGreen;
                AddressStatusSummary.Text="All address groups available";
            } else {
                AddressStatusButton.Content="○";AddressStatusButton.Foreground=secondary;
                AddressStatusSummary.Text="Checking history locations";
            }
            AddressStatusSummary.ToolTip=AddressStatusSummary.Text;
        }
        private void AddressStatus_Click(object sender,RoutedEventArgs e) {
            UpdateAddressStatus(backend!=null?backend.AddressStatus:0);
            AddressStatusPopup.IsOpen=!AddressStatusPopup.IsOpen;
        }
        private void PollStatus() {
            if(backend==null)return;
            var active=backend.Active;
            UpdateAddressStatus(active?backend.AddressStatus:0);
            var session=backend.SessionState;
            StartButton.IsEnabled=active && (session&1)!=0;
            StopButton.IsEnabled=active && (session&2)!=0;
            if(fetchPending && backend.FetchState!=1) {
                var failed=backend.FetchState==2;
                fetchPending=false;resolutionDirty=false;
                editors["renderWidth"].IsEnabled=true;editors["renderHeight"].IsEnabled=true;
                BackendLabel.Text=failed?"Fetch failed. Check the headset connection and active OpenXR runtime.":"";
            }
            if(fetchResolution!=null) {fetchResolution.IsEnabled=active&&!fetchPending;fetchResolution.Content=fetchPending?"Fetching...":"Fetch";}

            if(!active) {BackendLabel.Text="Native process stopped. Close this window and relaunch.";return;}
            var status=backend.ReadStatus();
            if(status!=StatusText.Text) {
                var offset=StatusText.VerticalOffset;
                StatusText.Text=status;
                StatusText.ScrollToVerticalOffset(offset);
            }
            StatusAge.Text="LIVE";
            RefreshSettings();
        }
        private void NativeAction(int n) {
            Keyboard.ClearFocus();
            try {if(backend!=null)backend.Action(n);} catch(Exception ex) {MessageBox.Show(this,ex.Message,"Native launcher",MessageBoxButton.OK,MessageBoxImage.Warning);}
        }
        private void Start_Click(object sender,RoutedEventArgs e)=>NativeAction(2);
        private void Stop_Click(object sender,RoutedEventArgs e)=>NativeAction(3);
        private void Recenter_Click(object sender,RoutedEventArgs e)=>NativeAction(4);
        private void Probe_Click(object sender,RoutedEventArgs e) {
            Keyboard.ClearFocus();
            try {
                resolutionDirty=false;
                backend.FetchResolution();fetchPending=true;
                editors["renderWidth"].IsEnabled=false;editors["renderHeight"].IsEnabled=false;
                fetchResolution.IsEnabled=false;fetchResolution.Content="Fetching...";
                BackendLabel.Text="";
            } catch(Exception ex) {BackendLabel.Text=ex.Message;}
        }
        private void Logs_Click(object sender,RoutedEventArgs e) {
            var path=Path.Combine(Path.GetDirectoryName(ini.FileName),"Logs");
            Directory.CreateDirectory(path);
            Process.Start(new ProcessStartInfo(path){UseShellExecute=true});
        }
        private void ResetCamera_Click(object s,RoutedEventArgs e) {
            if(MessageBox.Show(this,"Reset camera settings?","CheekyRender",MessageBoxButton.YesNo,MessageBoxImage.Question)==MessageBoxResult.Yes) {
                NativeAction(7);ScheduleRefresh();
            }
        }
        private void ResetAll_Click(object s,RoutedEventArgs e) {
            if(MessageBox.Show(this,"This will reset all settings to default.","CheekyRender",MessageBoxButton.YesNo,MessageBoxImage.Warning)==MessageBoxResult.Yes) {
                NativeAction(8);ScheduleRefresh();
            }
        }
        private void ScheduleRefresh() {
            var timer=new DispatcherTimer {Interval=TimeSpan.FromMilliseconds(350)};
            timer.Tick+=(ss,ee)=>{timer.Stop();RefreshSettings();};timer.Start();
        }
        private void Uninstall_Click(object s,RoutedEventArgs e) {
            NativeAction(6);
        }
        private void Donate_Click(object sender,RoutedEventArgs e) {
            var dialog=new Window {Title="Support CheekyRender",Owner=this,Width=380,Height=210,
                ResizeMode=ResizeMode.NoResize,WindowStartupLocation=WindowStartupLocation.CenterOwner,
                Background=Background,Foreground=Foreground,FontFamily=FontFamily,FontSize=14};
            var content=new StackPanel {Margin=new Thickness(24)};
            content.Children.Add(new TextBlock {Text="Thank you for supporting CheekyRender!",TextWrapping=TextWrapping.Wrap,Margin=new Thickness(0,0,0,18)});
            Action<string,string,string,string> link=(label,url,bg,fg)=> {
                var button=ActionButton(label,()=>Process.Start(new ProcessStartInfo(url){UseShellExecute=true}));
                button.Background=(Brush)new BrushConverter().ConvertFromString(bg);
                button.Foreground=(Brush)new BrushConverter().ConvertFromString(fg);
                button.Padding=new Thickness(14,9,14,9);content.Children.Add(button);
            };
            link("Stripe","https://donate.stripe.com/fZufZg5am97b0b12IO8ww00","#5267DF","#FFFFFF");
            link("Ko-fi","https://ko-fi.com/cheekykent","#CFAD8D","#302117");
            dialog.Content=content;dialog.ShowDialog();
        }
        private void Minimize_Click(object s,RoutedEventArgs e)=>WindowState=WindowState.Minimized;
        private void Maximize_Click(object s,RoutedEventArgs e)=>WindowState=WindowState==WindowState.Maximized?WindowState.Normal:WindowState.Maximized;
        private void Close_Click(object s,RoutedEventArgs e)=>Close();
    }
}
