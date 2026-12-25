using Microsoft.AspNetCore.Components.Web;
using Microsoft.AspNetCore.Components.WebAssembly.Hosting;
using UberLite.Blazor;
using UberLite.Blazor.Services;

var builder = WebAssemblyHostBuilder.CreateDefault(args);
builder.RootComponents.Add<App>("#app");
builder.RootComponents.Add<HeadOutlet>("head::after");

// Where the C++ server is. Empty (the default) = the same origin the page came from, which is the
// case when the server serves this app from web/blazor/. Set "ApiBase" in wwwroot/appsettings.json
// (e.g. "http://localhost:8080/") only if you run the app from somewhere else; that needs CORS.
var apiBase = builder.Configuration["ApiBase"];
var baseUri = string.IsNullOrWhiteSpace(apiBase)
    ? new Uri(new Uri(builder.HostEnvironment.BaseAddress), "/")
    : new Uri(apiBase.EndsWith('/') ? apiBase : apiBase + "/");

builder.Services.AddScoped(_ => new HttpClient { BaseAddress = baseUri });
builder.Services.AddScoped<BrowserStorage>();
builder.Services.AddScoped<AuthService>();
builder.Services.AddScoped<UberLiteApi>();

await builder.Build().RunAsync();
